# home-usage 서비스를 중지하고 제거한다 (관리자 권한 필요).
# Program Files 에 복사해 둔 바이너리도 함께 지운다.
param([string]$Name = 'home-usage')

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw '관리자 권한 PowerShell 에서 실행하세요.' }

sc.exe stop $Name
Start-Sleep -Seconds 2
sc.exe delete $Name
for ($i = 0; $i -lt 20; $i++) {
    sc.exe query $Name > $null 2>&1
    if ($LASTEXITCODE -ne 0) { break }
    Start-Sleep -Seconds 1
}

$installDir = Join-Path $env:ProgramFiles 'HomeCleanup'
$installedExe = Join-Path $installDir 'home-usage.exe'
if (Test-Path $installedExe) { Remove-Item $installedExe -Force }
if ((Test-Path $installDir) -and -not (Get-ChildItem $installDir -Force)) {
    Remove-Item $installDir -Force
}

# 트레이 UI 자동 시작 등록도 함께 해제한다 (서비스와 한 쌍으로 동작)
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
if (Get-ItemProperty -Path $runKey -Name 'HomeCleanupUi' -ErrorAction SilentlyContinue) {
    Remove-ItemProperty -Path $runKey -Name 'HomeCleanupUi'
}
