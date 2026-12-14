param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$OutDir = "",
    [string]$OutZip = "",
    [string[]]$BundleMods = @(),
    [switch]$SelfContained,
    [string]$Version = ""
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

$LauncherEx = Join-Path $RepoRoot "build\fc_launcher.exe"
$RuntimeDll = Join-Path $RepoRoot "build\fc_runtime.dll"
$AppProj = Join-Path $RepoRoot "app\FrostCompose.App\FrostCompose.App.csproj"
if (-not (Test-Path $AppProj)) {
    throw "App project not found: $AppProj"
}

$PublishTmp = Join-Path $RepoRoot ("dist\.publish_tmp_" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force -Path $PublishTmp | Out-Null

if ($SelfContained) {
    Write-Host "[package_portable] Publishing self-contained win-x64 app..." -ForegroundColor Cyan
    $pubArgs = @(
        "publish", $AppProj,
        "-c", $Configuration,
        "-r", "win-x64",
        "--self-contained", "true",
        "-p:Platform=x64",
        "-p:PublishTrimmed=false",
        "-p:PublishSingleFile=false",
        "-p:SatelliteResourceLanguages=zh-Hans%3Bzh-Hant%3Ben",
        "-o", $PublishTmp,
        "--nologo"
    )
} else {
    Write-Host "[package_portable] Publishing framework-dependent app..." -ForegroundColor Cyan
    $pubArgs = @(
        "publish", $AppProj,
        "-c", $Configuration,
        "--no-self-contained",
        "-p:Platform=x64",
        "-o", $PublishTmp,
        "--nologo"
    )
}
if (-not [string]::IsNullOrWhiteSpace($Version)) {
    $pubArgs += "-p:Version=$Version"
}
& dotnet @pubArgs
if ($LASTEXITCODE -ne 0) {
    if (Test-Path $PublishTmp) { Remove-Item -Path $PublishTmp -Recurse -Force -ErrorAction SilentlyContinue }
    throw "dotnet publish failed with exit code $LASTEXITCODE"
}
$AppBinDir = (Resolve-Path -LiteralPath $PublishTmp).ProviderPath.TrimEnd('\', '/')

try {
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
$DatapackDir = Join-Path $OutDir "datapacks-v3"
$BackupsDir  = Join-Path $OutDir "backups"
$StateDir    = Join-Path $OutDir "state"
$LogsDir     = Join-Path $OutDir "logs"

foreach ($d in @($OutDir, $BinDir, $ModsDir, $DatapackDir, $BackupsDir, $StateDir, $LogsDir)) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

# 1. Copy WPF desktop app files recursively (exclude PDB debug symbols)
$AppBinPrefix = $AppBinDir + [System.IO.Path]::DirectorySeparatorChar
Get-ChildItem -Path $AppBinDir -Recurse -File | Where-Object { $_.Extension -ne ".pdb" } | ForEach-Object {
    $full = $_.FullName
    if (-not $full.StartsWith($AppBinPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Unexpected file path outside publish dir: $full (base=$AppBinPrefix)"
    }
    $rel = $full.Substring($AppBinPrefix.Length).TrimStart('\', '/')
    $dest = Join-Path $OutDir $rel
    $destParent = Split-Path -Parent $dest
    if (-not (Test-Path $destParent)) {
        New-Item -ItemType Directory -Force -Path $destParent | Out-Null
    }
    Copy-Item -Path $full -Destination $dest -Force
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
} finally {
    if ($null -ne $PublishTmp -and (Test-Path $PublishTmp)) {
        Remove-Item -Path $PublishTmp -Recurse -Force -ErrorAction SilentlyContinue
    }
}
