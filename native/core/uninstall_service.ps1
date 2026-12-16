# home-usage 서비스를 중지하고 제거한다 (관리자 권한 필요).
param([string]$Name = 'home-usage')

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw '관리자 권한 PowerShell 에서 실행하세요.' }

sc.exe stop $Name
Start-Sleep -Seconds 2
sc.exe delete $Name
