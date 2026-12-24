# Home Cleanup 설치 프로그램(Setup.exe) 빌드
# 사용 예:
#   pwsh installer/build_release.ps1
#   pwsh installer/build_release.ps1 -Version 1.0.1 -SkipNativeBuild
#   pwsh installer/build_release.ps1 -SignCert .\cert.pfx -SignPassword pass
param(
    [string]$Version = "1.0.0",
    [switch]$SkipNativeBuild,
    [string]$SignCert = "",
    [string]$SignPassword = "",
    [string]$TimestampUrl = "http://timestamp.digicert.com"
)
$ErrorActionPreference = "Stop"

$repo = Split-Path $PSScriptRoot -Parent
$stageApp = Join-Path $PSScriptRoot "stage\app"
$outDir = Join-Path $PSScriptRoot "Output"
$setupExe = Join-Path $outDir "HomeCleanupSetup-$Version.exe"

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

function Invoke-Sign([string[]]$files) {
    if (-not $SignCert) { return }
    if (-not (Test-Path $SignCert)) { throw "서명 인증서를 찾을 수 없습니다: $SignCert" }
    $signtool = Find-SdkTool "signtool.exe"
    if (-not $signtool) { throw "signtool.exe 를 찾을 수 없습니다" }
    foreach ($f in $files) {
        Write-Host "sign: $f"
        $a = @("sign", "/fd", "SHA256", "/f", (Resolve-Path $SignCert).Path, "/tr", $TimestampUrl, "/td", "SHA256")
        if ($SignPassword) { $a += @("/p", $SignPassword) }
        $a += $f
        & $signtool @a
        if ($LASTEXITCODE -ne 0) { throw "signtool failed: $f" }
    }
}

# 1) 네이티브 도구 빌드 (임시 폴더에 빌드해 실행 중인 MCP 서버와 충돌하지 않는다)
$nativeRoot = if (Test-Path "R:\Temp") { "R:\Temp\opencode\hc-build" } else { Join-Path $env:TEMP "hc-build" }
$dbBuildDir = Join-Path $nativeRoot "db"
$coreBuildDir = Join-Path $nativeRoot "core"
$dbExe = Join-Path $dbBuildDir "Release\home-db.exe"
$usageExe = Join-Path $coreBuildDir "Release\home-usage.exe"
if (-not $SkipNativeBuild) {
    # cmake 진행 출력(stderr)이 ErrorActionPreference=Stop 에서 오류로 잡히지 않도록 구간만 완화한다
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    cmake -S (Join-Path $repo "native\db") -B $dbBuildDir -A x64 | Out-Null
    $dbCode = $LASTEXITCODE
    cmake --build $dbBuildDir --config Release | Out-Null
    $dbCode2 = $LASTEXITCODE
    cmake -S (Join-Path $repo "native\core") -B $coreBuildDir -A x64 | Out-Null
    $coreCode = $LASTEXITCODE
    cmake --build $coreBuildDir --config Release | Out-Null
    $coreCode2 = $LASTEXITCODE
    $ErrorActionPreference = $prevEap
    if ($dbCode -ne 0 -or $dbCode2 -ne 0) { throw "home-db build failed" }
    if ($coreCode -ne 0 -or $coreCode2 -ne 0) { throw "home-usage build failed" }
}
foreach ($f in @($dbExe, $usageExe)) {
    if (-not (Test-Path $f)) { throw "네이티브 exe 가 없습니다: $f (SkipNativeBuild 해제 후 다시 시도하세요)" }
}

# 2) UI publish (self-contained) + 페이로드 구성
Remove-Item (Join-Path $PSScriptRoot "stage") -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $stageApp | Out-Null
Write-Host "publish UI -> $stageApp"
& dotnet publish (Join-Path $repo "native\ui") -c Release -r win-x64 --self-contained true -p:PublishSingleFile=false `
    -p:SatelliteResourceLanguages="en%3Bko%3Bja%3Bzh-Hans%3Bzh-Hant%3Bes%3Bde%3Bfr" -o $stageApp
if ($LASTEXITCODE -ne 0) { throw "dotnet publish failed" }

Copy-Item $dbExe $stageApp -Force
Copy-Item $usageExe $stageApp -Force
Copy-Item (Join-Path $repo "schema.sql") $stageApp -Force
Copy-Item (Join-Path $repo "known_mappings.json") $stageApp -Force
$localMap = Join-Path $repo "known_mappings_local.json"
if (Test-Path $localMap) { Copy-Item $localMap $stageApp -Force }
Copy-Item (Join-Path $repo "native\core\install_service.ps1") $stageApp -Force
Copy-Item (Join-Path $repo "native\core\uninstall_service.ps1") $stageApp -Force
Remove-Item (Join-Path $stageApp "*.pdb") -Force -ErrorAction SilentlyContinue

# 3) 내부 PE 서명 (스토어 EXE/MSI 제출 요건: 신뢰 CA 체인의 인증서로 설치본+내부 PE 서명)
if ($SignCert) {
    Invoke-Sign @(
        (Join-Path $stageApp "home-db.exe"),
        (Join-Path $stageApp "home-usage.exe"),
        (Join-Path $stageApp "home-cleanup-ui.exe")
    )
}

# 4) Inno Setup 컴파일
$iscc = $null
foreach ($cand in @(
    (Join-Path $env:LOCALAPPDATA "Programs\Inno Setup 6\ISCC.exe"),
    (Join-Path ${env:ProgramFiles(x86)} "Inno Setup 6\ISCC.exe"),
    (Join-Path $env:ProgramFiles "Inno Setup 6\ISCC.exe")
)) {
    if (Test-Path $cand) { $iscc = $cand; break }
}
if (-not $iscc) {
    $cmd = Get-Command ISCC.exe -ErrorAction SilentlyContinue
    if ($cmd) { $iscc = $cmd.Source }
}
if (-not $iscc) {
    throw "ISCC.exe(Inno Setup)가 없습니다. winget install --id JRSoftware.InnoSetup -e --accept-package-agreements --accept-source-agreements 로 설치하세요."
}
New-Item -ItemType Directory -Force $outDir | Out-Null
& $iscc "/DMyAppVersion=$Version" (Join-Path $PSScriptRoot "HomeCleanup.iss")
if ($LASTEXITCODE -ne 0) { throw "ISCC failed" }
if (-not (Test-Path $setupExe)) { throw "Setup.exe 가 생성되지 않았습니다: $setupExe" }

# 5) 설치 프로그램 서명
if ($SignCert) { Invoke-Sign @($setupExe) }

Write-Host "Setup: $setupExe"
