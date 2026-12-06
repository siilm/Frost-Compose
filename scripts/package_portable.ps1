param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$OutDir = "",
    [string]$OutZip = "",
    [string[]]$BundleMods = @()
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$RepoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $RepoRoot "dist\FrostCompose-Portable"
}
if ([string]::IsNullOrWhiteSpace($OutZip)) {
    $OutZip = Join-Path $RepoRoot "dist\FrostCompose-Portable.zip"
}

$AppBinDir  = Join-Path $RepoRoot "app\FrostCompose.App\bin\x64\$Configuration\net10.0-windows"
$LauncherEx = Join-Path $RepoRoot "build\fc_launcher.exe"
$RuntimeDll = Join-Path $RepoRoot "build\fc_runtime.dll"

foreach ($req in @($LauncherEx, $RuntimeDll, (Join-Path $AppBinDir "FrostCompose.exe"))) {
    if (-not (Test-Path $req)) {
        throw "Required build artifact missing: $req (run scripts/build.ps1 and scripts/build_app.ps1 first)"
    }
}

Write-Host "[package_portable] Assembling portable package in: $OutDir" -ForegroundColor Cyan
if (Test-Path $OutDir) {
    Remove-Item -Path $OutDir -Recurse -Force
}

$BinDir      = Join-Path $OutDir "bin"
$ModsDir     = Join-Path $OutDir "mods"
$DatapackDir = Join-Path $OutDir "datapack"
$BackupsDir  = Join-Path $OutDir "backups"
$StateDir    = Join-Path $OutDir "state"
$LogsDir     = Join-Path $OutDir "logs"

foreach ($d in @($OutDir, $BinDir, $ModsDir, $DatapackDir, $BackupsDir, $StateDir, $LogsDir)) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

# 1. Copy WPF desktop app files (exclude PDB debug symbols for clean release)
Get-ChildItem -Path $AppBinDir -File | Where-Object { $_.Extension -ne ".pdb" } | ForEach-Object {
    Copy-Item -Path $_.FullName -Destination (Join-Path $OutDir $_.Name) -Force
}

# 2. Copy native C++ launcher & runtime into bin/
Copy-Item -Path $LauncherEx -Destination (Join-Path $BinDir "fc_launcher.exe") -Force
Copy-Item -Path $RuntimeDll -Destination (Join-Path $BinDir "fc_runtime.dll") -Force

# 3. Optionally pre-install bundled .fcmod packages into mods/
$enabledIds = @()
foreach ($pkg in $BundleMods) {
    if ([string]::IsNullOrWhiteSpace($pkg)) { continue }
    $resolvedPkg = if ([System.IO.Path]::IsPathRooted($pkg)) { $pkg } else { Join-Path $RepoRoot $pkg }
    if (-not (Test-Path $resolvedPkg)) {
        throw "Bundled .fcmod package not found: $resolvedPkg"
    }

    $tmpExtract = Join-Path $env:TEMP ("fc_bundle_" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
    try {
        [System.IO.Compression.ZipFile]::ExtractToDirectory($resolvedPkg, $tmpExtract)
        $manifestPath = Join-Path $tmpExtract "mod.json"
        if (-not (Test-Path $manifestPath)) {
            $nested = Get-ChildItem -Path $tmpExtract -Filter "mod.json" -Recurse | Select-Object -First 1
            if ($null -eq $nested) {
                throw "Invalid .fcmod (missing mod.json): $resolvedPkg"
            }
            $modSrcRoot = $nested.Directory.FullName
            $manifestPath = $nested.FullName
        } else {
            $modSrcRoot = $tmpExtract
        }

        $manifest = Get-Content -Path $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $modId = [string]$manifest.id
        if ([string]::IsNullOrWhiteSpace($modId)) {
            throw "Invalid .fcmod (empty id in mod.json): $resolvedPkg"
        }

        $targetModDir = Join-Path $ModsDir $modId
        if (Test-Path $targetModDir) { Remove-Item -Path $targetModDir -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $targetModDir | Out-Null
        Copy-Item -Path (Join-Path $modSrcRoot "*") -Destination $targetModDir -Recurse -Force

        $enableDefault = $true
        if ($null -ne $manifest.PSObject.Properties["enabled_by_default"]) {
            $enableDefault = [bool]$manifest.enabled_by_default
        }
        if ($enableDefault) {
            $enabledIds += $modId
        }
        Write-Host "[package_portable] Bundled mod: $modId (enabled=$enableDefault)" -ForegroundColor DarkCyan
    }
    finally {
        if (Test-Path $tmpExtract) { Remove-Item -Path $tmpExtract -Recurse -Force }
    }
}

$enabledJson = ([ordered]@{ enabled = $enabledIds }) | ConvertTo-Json -Depth 3
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText((Join-Path $ModsDir "enabled_mods.json"), $enabledJson, $utf8NoBom)

# 4. Create portable .zip archive
if (Test-Path $OutZip) {
    Remove-Item -Path $OutZip -Force
}
$zipParent = Split-Path -Parent $OutZip
if (-not (Test-Path $zipParent)) { New-Item -ItemType Directory -Force -Path $zipParent | Out-Null }
[System.IO.Compression.ZipFile]::CreateFromDirectory($OutDir, $OutZip, [System.IO.Compression.CompressionLevel]::Optimal, $false)

$zipInfo = Get-Item $OutZip
Write-Host ("[package_portable] Done! Portable dir: {0}" -f $OutDir) -ForegroundColor Green
Write-Host ("[package_portable] Done! Portable zip: {0} ({1:N2} MB)" -f $OutZip, ($zipInfo.Length / 1MB)) -ForegroundColor Green
