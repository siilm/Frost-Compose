param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$Version = "",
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
$dotnetArgs = @("build", $SlnPath, "-c", $Configuration, "-p:Platform=x64", "--nologo")
if (-not [string]::IsNullOrWhiteSpace($Version)) {
    $dotnetArgs += "-p:Version=$Version"
}
& dotnet @dotnetArgs
if ($LASTEXITCODE -ne 0) {
    throw "dotnet build failed with exit code $LASTEXITCODE"
}

# Optionally build and stage any locally installed mod Tier-2 UI plugin projects (mods/ is gitignored)
$ModsRoot = Join-Path $RepoRoot "mods"
if (Test-Path $ModsRoot) {
    $LocalUiProjects = Get-ChildItem -Path $ModsRoot -Filter "*.csproj" -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.Directory.Name -ieq "ui" }
    foreach ($proj in $LocalUiProjects) {
        Write-Host "[build_app] Building local mod UI plugin: $($proj.Name)..." -ForegroundColor DarkCyan
        dotnet build $proj.FullName -c $Configuration -p:Platform=x64 --nologo
        if ($LASTEXITCODE -ne 0) {
            throw "Failed building local mod UI plugin: $($proj.FullName)"
        }
        $asmName = [System.IO.Path]::GetFileNameWithoutExtension($proj.Name)
        $uiDir   = $proj.Directory.FullName
        $dllSrc  = Join-Path $uiDir "bin\x64\$Configuration\net10.0-windows\$asmName.dll"
        $depsSrc = Join-Path $uiDir "bin\x64\$Configuration\net10.0-windows\$asmName.deps.json"
        if (Test-Path $dllSrc) {
            Copy-Item -Path $dllSrc -Destination (Join-Path $uiDir "$asmName.dll") -Force
        }
        if (Test-Path $depsSrc) {
            Copy-Item -Path $depsSrc -Destination (Join-Path $uiDir "$asmName.deps.json") -Force
        }
    }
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
