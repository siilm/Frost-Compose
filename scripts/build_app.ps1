param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$SlnPath = Join-Path $RepoRoot "app\FrostCompose.App.sln"
$OutDir = Join-Path $RepoRoot "build\app"

if (-not (Test-Path $SlnPath)) {
    throw "Solution not found: $SlnPath"
}

Write-Host "[build_app] Building FrostCompose.App.sln ($Configuration|x64)..." -ForegroundColor Cyan
dotnet build $SlnPath -c $Configuration -p:Platform=x64 --nologo
if ($LASTEXITCODE -ne 0) {
    throw "dotnet build failed with exit code $LASTEXITCODE"
}

if (-not $SkipTests) {
    $TestExe = Join-Path $RepoRoot "app\FrostCompose.App.Tests\bin\x64\$Configuration\net10.0-windows\FrostCompose.App.Tests.exe"
    if (-not (Test-Path $TestExe)) {
        throw "Test runner executable not found: $TestExe"
    }
    Write-Host "[build_app] Running FrostCompose.App.Tests..." -ForegroundColor Cyan
    & $TestExe
    if ($LASTEXITCODE -ne 0) {
        throw "FrostCompose.App.Tests failed with exit code $LASTEXITCODE"
    }
}

$AppBinDir = Join-Path $RepoRoot "app\FrostCompose.App\bin\x64\$Configuration\net10.0-windows"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Copy-Item -Path (Join-Path $AppBinDir "*") -Destination $OutDir -Recurse -Force

Write-Host "[build_app] Done! Output copied to: $OutDir\FrostCompose.exe" -ForegroundColor Green
