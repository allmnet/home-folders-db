# MSIX(스토어) 패키지 빌드
# 사용 예:
#   pwsh store/build_msix.ps1
#   pwsh store/build_msix.ps1 -Version 1.0.1.0 -IdentityName 1234ABCD.HomeCleanup `
#       -Publisher "CN=..." -PublisherDisplayName "allmnet"
# 서명(사이드로드 테스트용):
#   pwsh store/build_msix.ps1 -Sign -CertPath .\test.pfx -CertPassword pass
param(
    [string]$Version = "1.0.0.0",
    [string]$IdentityName = "",
    [string]$Publisher = "",
    [string]$PublisherDisplayName = "",
    [string]$HomeDb = "",
    [switch]$Sign,
    [string]$CertPath = "",
    [string]$CertPassword = ""
)
$ErrorActionPreference = "Stop"
if ($Version -notmatch '^\d+\.\d+\.\d+\.\d+$') { throw "-Version 은 4자리 숫자여야 합니다 (예: 1.0.0.0)" }

$repo = Split-Path $PSScriptRoot -Parent
$ui = Join-Path $repo "native\ui"
$outDir = Join-Path $ui "bin\msix"
$layout = Join-Path $outDir "layout"
$msix = Join-Path $outDir "HomeCleanup_$Version.msix"

function Find-SdkTool([string]$name) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $kits = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10\bin"
    if (Test-Path $kits) {
        $hit = Get-ChildItem $kits -Recurse -Filter $name -ErrorAction SilentlyContinue |
               Where-Object { $_.FullName -match '\\x64\\' } |
               Sort-Object FullName -Descending | Select-Object -First 1
        if ($hit) { return $hit.FullName }
    }
    return $null
}

$makeappx = Find-SdkTool "MakeAppx.exe"
if (-not $makeappx) { throw "MakeAppx.exe 를 찾을 수 없습니다. Windows 10/11 SDK 를 설치하세요." }

Remove-Item $layout -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $layout | Out-Null

Write-Host "publish: $layout"
& dotnet publish $ui -c Release -r win-x64 --self-contained true -p:PublishSingleFile=false `
    -p:SatelliteResourceLanguages="en%3Bko%3Bja%3Bzh-Hans%3Bzh-Hant%3Bes%3Bde%3Bfr" -o $layout
if ($LASTEXITCODE -ne 0) { throw "dotnet publish failed" }

New-Item -ItemType Directory -Force (Join-Path $layout "Assets") | Out-Null
Copy-Item (Join-Path $ui "Assets\*") (Join-Path $layout "Assets") -Force
Remove-Item (Join-Path $layout "*.pdb") -Force -ErrorAction SilentlyContinue

# UI 의 "지금 스캔"이 쓰는 home-db.exe 를 패키지에 포함한다
if (-not $HomeDb) { $HomeDb = Join-Path $repo "native\db\build\Release\home-db.exe" }
if (Test-Path $HomeDb) {
    Copy-Item $HomeDb $layout -Force
} else {
    Write-Warning "home-db.exe 를 찾을 수 없습니다: $HomeDb (스캔 기능이 동작하지 않습니다)"
}

# home-db 가 exe 옆에서 찾는 데이터 파일들
Copy-Item (Join-Path $repo "schema.sql") $layout -Force
Copy-Item (Join-Path $repo "known_mappings.json") $layout -Force
$localMap = Join-Path $repo "known_mappings_local.json"
if (Test-Path $localMap) { Copy-Item $localMap $layout -Force }

$manifest = Get-Content (Join-Path $PSScriptRoot "Package.appxmanifest") -Raw -Encoding UTF8
$manifest = $manifest.Replace("__VERSION__", $Version)
if ($IdentityName) { $manifest = $manifest.Replace("__IDENTITY_NAME__", $IdentityName) }
if ($Publisher) { $manifest = $manifest.Replace("__PUBLISHER__", $Publisher) }
if ($PublisherDisplayName) { $manifest = $manifest.Replace("__PUBLISHER_DISPLAY_NAME__", $PublisherDisplayName) }
if ($manifest -match '__[A-Z_]+__') {
    Write-Warning "Package.appxmanifest 에 치환되지 않은 값이 있습니다: $($Matches[0]) (Store 제출 전 Partner Center 값으로 채우세요)"
}
Set-Content (Join-Path $layout "AppxManifest.xml") $manifest -Encoding UTF8

& $makeappx pack /d $layout /p $msix /o
if ($LASTEXITCODE -ne 0) { throw "MakeAppx failed" }

if ($Sign) {
    if (-not $CertPath -or -not (Test-Path $CertPath)) { throw "-Sign 에는 존재하는 -CertPath(.pfx) 가 필요합니다" }
    $signtool = Find-SdkTool "signtool.exe"
    if (-not $signtool) { throw "signtool.exe 를 찾을 수 없습니다" }
    $signArgs = @("sign", "/fd", "SHA256", "/f", (Resolve-Path $CertPath).Path)
    if ($CertPassword) { $signArgs += @("/p", $CertPassword) }
    $signArgs += $msix
    & $signtool @signArgs
    if ($LASTEXITCODE -ne 0) { throw "signtool sign failed" }
}

Write-Host "MSIX: $msix"
