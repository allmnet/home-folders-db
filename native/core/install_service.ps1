# home-usage 수집기를 Windows 서비스로 설치한다.
# 관리자 권한 PowerShell 에서 실행:
#   .\install_service.ps1 -Database "C:\path\to\home_folders.db"
# 제거: .\uninstall_service.ps1
#
# 보안:
#  - 서비스(LocalSystem) 바이너리는 사용자 쓰기 가능 위치(레포 build 폴더)에 두지 않고
#    %ProgramFiles%\HomeCleanup 으로 복사해 설치한다 (권한 상승 방지).
#  - DB 폴더 ACL 은 전체 Users 가 아닌 설치를 실행한 사용자만 Modify 로 제한한다.
#    (수집기가 SYSTEM 으로 만든 -wal/-shm 은 폴더 생성 권한이 있어야 사용자 도구가 연다.)
param(
    [string]$Exe,
    [Parameter(Mandatory = $true)][string]$Database,
    [string]$Root = $env:USERPROFILE,
    [string]$Log,
    [string]$Name = 'home-usage'
)

$ErrorActionPreference = 'Stop'
# param 기본값에서는 $PSScriptRoot 가 비어 있을 수 있어 본문에서 해석한다
if (-not $Exe) { $Exe = Join-Path $PSScriptRoot 'build\Release\home-usage.exe' }
if (-not $Log) { $Log = Join-Path $env:LOCALAPPDATA 'home-folders-db\home-usage.log' }
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw '관리자 권한 PowerShell 에서 실행하세요.' }
if (-not (Test-Path $Exe)) { throw "home-usage.exe 를 찾을 수 없습니다: $Exe" }
if (-not (Test-Path $Database)) { throw "DB 파일이 없습니다: $Database" }
New-Item -ItemType Directory -Force (Split-Path $Log) | Out-Null

# 기존 서비스가 있으면 정리 후 재생성 (삭제 완료까지 대기 — 안 그러면 create 가 1073 으로 실패)
sc.exe stop $Name | Out-Null
sc.exe delete $Name | Out-Null
for ($i = 0; $i -lt 20; $i++) {
    sc.exe query $Name > $null 2>&1
    if ($LASTEXITCODE -ne 0) { break }
    Start-Sleep -Seconds 1
}

# 바이너리를 Program Files 로 복사 (LocalSystem 이 사용자 쓰기 가능 폴더의 exe 를 실행하지 않는다)
$installDir = Join-Path $env:ProgramFiles 'HomeCleanup'
New-Item -ItemType Directory -Force $installDir | Out-Null
$installedExe = Join-Path $installDir 'home-usage.exe'
Copy-Item -Force $Exe $installedExe
icacls $installDir /grant "Users:(OI)(CI)RX" /Q | Out-Null

# DB 폴더: 설치한 사용자만 Modify (SYSTEM 은 기본 Full Control)
# 주의: LocalSystem 이 만든 SQLite WAL 파일 소유자가 SYSTEM 이 되어, 사용자 계정 도구(UI 등)가
# DB를 못 여는 경우가 있을 수 있다. 그래서 DB 폴더와 기존 WAL 파일에 해당 사용자만 권한을 준다.
$dbDir = Split-Path -Parent $Database
$currentUser = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
icacls $dbDir /grant "${currentUser}:(OI)(CI)M" /Q | Out-Null
foreach ($suffix in '', '-wal', '-shm') {
    $f = $Database + $suffix
    if (Test-Path $f) { icacls $f /grant "${currentUser}:M" /Q | Out-Null }
}

# 서비스는 LocalSystem 으로 돌기 때문에 사용자 홈/DB/로그 경로를 명시적으로 넘긴다.
$binPath = "`"$installedExe`" --service --service-name $Name --db `"$Database`" --root `"$Root`" --log `"$Log`""
# sc.exe create 는 공백 포함 경로 + 내장 따옴표를 PowerShell 이 재인용하며 깨질 수 있어 New-Service 를 쓴다.
New-Service -Name $Name -BinaryPathName $binPath -DisplayName "Home folder usage tracker" `
    -Description "Home/AppData 폴더 사용 추적 수집기 (home-folders-db)" -StartupType Automatic
# 충돌/종료 시 60초 후 자동 재시작 (실패 복구)
sc.exe failure $Name reset= 86400 actions= restart/60000/restart/60000/restart/60000 | Out-Null
Start-Service $Name
Get-Service $Name

# 트레이 UI 자동 시작 등록 + 지금 트레이로 실행 (서비스를 켜면 시스템 트레이에도 보이게)
$uiExe = $null
foreach ($cand in @(
    (Join-Path $PSScriptRoot 'home-cleanup-ui.exe'),
    (Join-Path $PSScriptRoot '..\ui\bin\Release\net8.0-windows\home-cleanup-ui.exe')
)) {
    if (Test-Path $cand) { $uiExe = $cand; break }
}
if ($uiExe -and (Test-Path $uiExe)) {
    $runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
    New-Item -Path $runKey -Force | Out-Null
    Set-ItemProperty -Path $runKey -Name 'HomeCleanupUi' -Value "`"$uiExe`" --tray"
    Start-Process $uiExe -ArgumentList '--tray'
} else {
    Write-Warning "home-cleanup-ui.exe 를 찾을 수 없어 트레이 자동 시작을 건너뜁니다: $uiExe"
}
