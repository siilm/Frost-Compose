param(
    [string]$MsysBin = ""
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot

if ([string]::IsNullOrWhiteSpace($MsysBin)) {
    if (-not [string]::IsNullOrWhiteSpace($env:FC_MSYS_BIN)) {
        $MsysBin = $env:FC_MSYS_BIN
    } elseif (Test-Path "C:\msys64\ucrt64\bin\gcc.exe") {
        $MsysBin = "C:\msys64\ucrt64\bin"
    } else {
        $gccCmd = Get-Command "gcc.exe" -ErrorAction SilentlyContinue
        if ($null -ne $gccCmd) {
            $MsysBin = Split-Path -Parent $gccCmd.Source
        }
    }
}
$Gcc = if ([string]::IsNullOrWhiteSpace($MsysBin)) { "" } else { Join-Path $MsysBin "gcc.exe" }
if ([string]::IsNullOrWhiteSpace($Gcc) -or -not (Test-Path $Gcc)) {
    throw "MSYS2 UCRT64 gcc.exe not found for C11 SDK syntax check."
}

# 1. Core vs mods/ isolation & hardcoded mod-name audit
Write-Host "[verify_ci] Checking mod-agnostic core boundaries..." -ForegroundColor Cyan
$ForbiddenRegex = "bf1bot|bf1-robot|Battlefield-Director"
$ScanDirs = @(
    (Join-Path $RepoRoot "app\FrostCompose.App"),
    (Join-Path $RepoRoot "app\FrostCompose.ModUI.Contracts"),
    (Join-Path $RepoRoot "runtime"),
    (Join-Path $RepoRoot "launcher"),
    (Join-Path $RepoRoot "server"),
    (Join-Path $RepoRoot "docs\dev")
)
foreach ($dir in $ScanDirs) {
    if (-not (Test-Path $dir)) { continue }
    $hits = Get-ChildItem -Path $dir -Recurse -File |
        Where-Object { $_.FullName -notmatch '[\\/](bin|obj)[\\/]' } |
        Select-String -Pattern $ForbiddenRegex
    if ($hits) {
        $sample = ($hits | Select-Object -First 5 | ForEach-Object { "$($_.Path):$($_.LineNumber): $($_.Line.Trim())" }) -join "`n"
        throw "Mod-specific identifier found in core path ${dir}:`n$sample"
    }
}
Write-Host "[verify_ci] Mod-agnostic check: PASS" -ForegroundColor Green

# 2. Byte-for-byte SHA-256 sync check between live SDK/Contracts and docs/dev/api/
Write-Host "[verify_ci] Verifying docs/dev/api parity against SSOT..." -ForegroundColor Cyan
$SyncPairs = @(
    @("runtime\sdk\fc_sdk.h", "docs\dev\api\native\fc_sdk.h"),
    @("app\FrostCompose.ModUI.Contracts\FrostCompose.ModUI.Contracts.csproj", "docs\dev\api\dotnet\FrostCompose.ModUI.Contracts\FrostCompose.ModUI.Contracts.csproj"),
    @("app\FrostCompose.ModUI.Contracts\IModConfigProvider.cs", "docs\dev\api\dotnet\FrostCompose.ModUI.Contracts\IModConfigProvider.cs"),
    @("app\FrostCompose.ModUI.Contracts\ModManifest.cs", "docs\dev\api\dotnet\FrostCompose.ModUI.Contracts\ModManifest.cs")
)
$sha = [System.Security.Cryptography.SHA256]::Create()
try {
    foreach ($pair in $SyncPairs) {
        $p1 = Join-Path $RepoRoot $pair[0]
        $p2 = Join-Path $RepoRoot $pair[1]
        if (-not (Test-Path $p1)) { throw "Missing SSOT file: $p1" }
        if (-not (Test-Path $p2)) { throw "Missing docs/dev API mirror: $p2" }
        $h1 = ([BitConverter]::ToString($sha.ComputeHash([System.IO.File]::ReadAllBytes($p1)))).Replace("-", "")
        $h2 = ([BitConverter]::ToString($sha.ComputeHash([System.IO.File]::ReadAllBytes($p2)))).Replace("-", "")
        if ($h1 -ne $h2) {
            throw "API sync mismatch: $($pair[0]) ($h1) != $($pair[1]) ($h2)"
        }
        Write-Host ("  SYNC OK: {0} ({1})" -f $pair[1], $h1.Substring(0, 12))
    }
}
finally {
    $sha.Dispose()
}

# 3. Compile checks on docs/dev/api companion SDKs
Write-Host "[verify_ci] Checking C11 header syntax in docs/dev/api/native/fc_sdk.h..." -ForegroundColor Cyan
& $Gcc -std=c11 -Wall -Wextra -Werror -fsyntax-only -x c (Join-Path $RepoRoot "docs\dev\api\native\fc_sdk.h")
if ($LASTEXITCODE -ne 0) {
    throw "C11 syntax check failed for docs/dev/api/native/fc_sdk.h"
}

Write-Host "[verify_ci] Building docs/dev/api/dotnet/FrostCompose.ModUI.Contracts..." -ForegroundColor Cyan
$ContractsProj = Join-Path $RepoRoot "docs\dev\api\dotnet\FrostCompose.ModUI.Contracts\FrostCompose.ModUI.Contracts.csproj"
$ContractsDir  = Split-Path -Parent $ContractsProj
& dotnet build $ContractsProj -c Release -p:Platform=x64 --nologo
if ($LASTEXITCODE -ne 0) {
    throw "Companion Contracts build failed"
}
Remove-Item (Join-Path $ContractsDir "bin"), (Join-Path $ContractsDir "obj") -Recurse -Force -ErrorAction SilentlyContinue
Write-Host "[verify_ci] All CI gates PASSED." -ForegroundColor Green
