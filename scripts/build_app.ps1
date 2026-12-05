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

# Stage built mod UI plugin DLLs alongside their mod.json manifest BEFORE running tests
$Bf1RobotUiDll = Join-Path $RepoRoot "mods\bf1-robot\ui\bin\x64\$Configuration\net10.0-windows\FrostCompose.Mod.Bf1Robot.UI.dll"
$Bf1RobotUiDeps = Join-Path $RepoRoot "mods\bf1-robot\ui\bin\x64\$Configuration\net10.0-windows\FrostCompose.Mod.Bf1Robot.UI.deps.json"
if (Test-Path $Bf1RobotUiDll) {
    Copy-Item -Path $Bf1RobotUiDll -Destination (Join-Path $RepoRoot "mods\bf1-robot\ui\FrostCompose.Mod.Bf1Robot.UI.dll") -Force
}
if (Test-Path $Bf1RobotUiDeps) {
    Copy-Item -Path $Bf1RobotUiDeps -Destination (Join-Path $RepoRoot "mods\bf1-robot\ui\FrostCompose.Mod.Bf1Robot.UI.deps.json") -Force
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
