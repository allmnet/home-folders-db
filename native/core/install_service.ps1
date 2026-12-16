# home-usage 수집기를 Windows 서비스로 설치한다.
# 관리자 권한 PowerShell 에서 실행:
#   .\install_service.ps1 -Database "C:\path\to\home_folders.db"
# 제거: .\uninstall_service.ps1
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

# 기존 서비스가 있으면 정리 후 재생성
sc.exe stop $Name | Out-Null
sc.exe delete $Name | Out-Null
Start-Sleep -Seconds 1

# 서비스는 LocalSystem 으로 돌기 때문에 사용자 홈/DB/로그 경로를 명시적으로 넘긴다
$binPath = "`"$Exe`" --service --db `"$Database`" --root `"$Root`" --log `"$Log`""
sc.exe create $Name binPath= $binPath start= auto DisplayName= "Home folder usage tracker"
sc.exe description $Name "Home/AppData 폴더 사용 추적 수집기 (home-folders-db)"
sc.exe start $Name
sc.exe query $Name
