# native home-db 통합 테스트: subtree 폴더/개별 파일 추적, stale 판정, 오래된 파일 목록
# 사용: pwsh tests/test_native_subtree.ps1 -HomeDb native/db/build/Release/home-db.exe
param(
    [string]$HomeDb = "native/db/build/Release/home-db.exe"
)
$ErrorActionPreference = "Stop"
if (-not (Test-Path $HomeDb)) { throw "home-db.exe not found: $HomeDb" }
$HomeDb = (Resolve-Path $HomeDb).Path

$tmp = Join-Path $env:TEMP ("home-db-test-" + [guid]::NewGuid().ToString("N"))
$tree = Join-Path $tmp "tree"
$treeB = Join-Path $tmp "treeB"
$db = Join-Path $tmp "test.db"
New-Item -ItemType Directory -Force (Join-Path $tree "alpha\beta") | Out-Null
New-Item -ItemType Directory -Force $treeB | Out-Null
Set-Content (Join-Path $tree "root.txt") ("x" * 100)
Set-Content (Join-Path $tree "alpha\beta\deep.txt") ("y" * 200)
Set-Content (Join-Path $tree "old.txt") ("z" * 300)
(Get-Item (Join-Path $tree "old.txt")).LastWriteTime = (Get-Date).AddDays(-120)
Set-Content (Join-Path $treeB "other.txt") ("w" * 50)

function Invoke-HomeDbRaw([string[]]$Arguments) {
    # Windows PowerShell 5.1: 네이티브 stderr 는 ErrorActionPreference=Stop 에서 예외가 된다
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $out = & $HomeDb @Arguments 2>$null
    $code = $LASTEXITCODE
    $ErrorActionPreference = $prev
    if ($code -ne 0) { throw "home-db failed ($code): $($Arguments -join ' ')" }
    return ($out -join "`n")
}
function Invoke-HomeDbJson([string[]]$Arguments) {
    return (Invoke-HomeDbRaw $Arguments) | ConvertFrom-Json
}
function Assert-True($Condition, [string]$Message) {
    if (-not $Condition) { throw "ASSERT FAILED: $Message" }
}
function Invoke-Scan([string]$Path) {
    Invoke-HomeDbRaw @("scan", "--db", $db, "--subtree", $Path, "--track-files", "--no-probe") | Out-Null
}
function Get-Files([string]$Path) {
    return @(Invoke-HomeDbJson @("query", "files", "--db", $db, $Path, "--recursive", "--limit", "100"))
}

try {
    # 1) subtree + 개별 파일 추적
    Invoke-Scan $tree
    $files = Get-Files $tree
    Assert-True ($files.Count -eq 3) "expected 3 files, got $($files.Count)"
    $deep = $files | Where-Object { $_.name -eq "deep.txt" }
    Assert-True ($null -ne $deep -and $deep.is_present -eq 1) "deep.txt should be present"

    # 2) 파일 삭제 후 재스캔 -> is_present=0 (이력 보존)
    Remove-Item (Join-Path $tree "alpha\beta\deep.txt") -Force
    Invoke-Scan $tree
    $deep = (Get-Files $tree) | Where-Object { $_.name -eq "deep.txt" }
    Assert-True ($null -ne $deep -and $deep.is_present -eq 0) "deleted deep.txt should be is_present=0"

    # 3) 다른 subtree 만 스캔한 회차 -> 훑지 않은 디렉터리의 파일 기록은 지우지 않는다
    Invoke-Scan $treeB
    $root = (Get-Files $tree) | Where-Object { $_.name -eq "root.txt" }
    Assert-True ($null -ne $root -and $root.is_present -eq 1) "root.txt must be kept when its subtree is unscanned"

    # 4) N일 이상 접근 없는 파일 목록 (수정 시각 fallback)
    $stale = @(Invoke-HomeDbJson @("query", "stale-files", "--db", $db, "--days", "30", "--limit", "100"))
    Assert-True ($stale.Count -ge 1) "stale-files should list old.txt"
    Assert-True (($stale | Where-Object { $_.name -eq "old.txt" }).Count -eq 1) "old.txt should be stale"
    Assert-True (($stale | Where-Object { $_.name -eq "root.txt" }).Count -eq 0) "root.txt should not be stale"

    # 5) MCP stale_files 도구
    $rpc = @(
        '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}}',
        ('{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"stale_files","arguments":{"days":30,"limit":10}}}')
    ) -join "`n"
    $mcpPrev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $mcpOut = ($rpc | & $HomeDb mcp --db $db 2>$null) | Select-Object -Last 1
    $ErrorActionPreference = $mcpPrev
    $mcp = $mcpOut | ConvertFrom-Json
    Assert-True ($mcp.result.content[0].text -match 'old\.txt') "MCP stale_files should return old.txt"

    Write-Output "PASS: subtree/files/stale integration test"
}
finally {
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
