param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$Version = "0.1.0",
    [string]$ReleaseDir = ""
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$RepoRoot = Split-Path -Parent $PSScriptRoot
$CleanVer = $Version.Trim()
if ($CleanVer.StartsWith("v", [System.StringComparison]::OrdinalIgnoreCase)) {
    $CleanVer = $CleanVer.Substring(1)
}
if ([string]::IsNullOrWhiteSpace($CleanVer)) {
    throw "Version cannot be empty"
}

if ([string]::IsNullOrWhiteSpace($ReleaseDir)) {
    $ReleaseDir = Join-Path $RepoRoot "dist\release"
}
if (Test-Path $ReleaseDir) {
    Remove-Item -Path $ReleaseDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $ReleaseDir | Out-Null

$StageBase = Join-Path $RepoRoot "dist\release_stage"
if (Test-Path $StageBase) {
    Remove-Item -Path $StageBase -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $StageBase | Out-Null

try {
    # 1. Standard framework-dependent portable package: "Frost Compose_<ver>.zip"
    $StdDir = Join-Path $StageBase "std"
    $StdZip = Join-Path $ReleaseDir ("Frost Compose_{0}.zip" -f $CleanVer)
    & (Join-Path $PSScriptRoot "package_portable.ps1") `
        -Configuration $Configuration `
        -OutDir $StdDir `
        -OutZip $StdZip `
        -Version $CleanVer

    # 2. Full self-contained package (runtime-included): "Frost Compose_<ver>-full.zip"
    $FullDir = Join-Path $StageBase "full"
    $FullZip = Join-Path $ReleaseDir ("Frost Compose_{0}-full.zip" -f $CleanVer)
    & (Join-Path $PSScriptRoot "package_portable.ps1") `
        -Configuration $Configuration `
        -OutDir $FullDir `
        -OutZip $FullZip `
        -SelfContained `
        -Version $CleanVer

    # 3. Mod SDK & developer docs package: "FrostCompose-ModSDK-<ver>.zip"
    $DevSrc = Join-Path $RepoRoot "docs\dev"
    if (-not (Test-Path $DevSrc)) {
        throw "Mod SDK directory not found: $DevSrc"
    }
    $SdkStage = Join-Path $StageBase "modsdk"
    New-Item -ItemType Directory -Force -Path $SdkStage | Out-Null
    Get-ChildItem -Path $DevSrc -Recurse -File | ForEach-Object {
        $rel = $_.FullName.Substring($DevSrc.Length).TrimStart('\', '/')
        if ($rel -match '(^|[\\/])(bin|obj)([\\/]|$)') { return }
        $dest = Join-Path $SdkStage $rel
        $destParent = Split-Path -Parent $dest
        if (-not (Test-Path $destParent)) {
            New-Item -ItemType Directory -Force -Path $destParent | Out-Null
        }
        Copy-Item -Path $_.FullName -Destination $dest -Force
    }
    $SdkZip = Join-Path $ReleaseDir ("FrostCompose-ModSDK-{0}.zip" -f $CleanVer)
    [System.IO.Compression.ZipFile]::CreateFromDirectory(
        $SdkStage,
        $SdkZip,
        [System.IO.Compression.CompressionLevel]::Optimal,
        $false
    )
    $sdkInfo = Get-Item $SdkZip
    Write-Host ("[package_release] Done! ModSDK zip: {0} ({1:N2} KB)" -f $SdkZip, ($sdkInfo.Length / 1KB)) -ForegroundColor Green

    # 4. SHA256SUMS.txt
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $sumLines = @()
        foreach ($zipPath in @($StdZip, $FullZip, $SdkZip)) {
            $bytes = [System.IO.File]::ReadAllBytes($zipPath)
            $hash = ([BitConverter]::ToString($sha.ComputeHash($bytes))).Replace("-", "").ToLowerInvariant()
            $name = [System.IO.Path]::GetFileName($zipPath)
            $sumLines += "$hash  $name"
        }
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllLines((Join-Path $ReleaseDir "SHA256SUMS.txt"), $sumLines, $utf8NoBom)
    }
    finally {
        $sha.Dispose()
    }

    Write-Host "[package_release] Release artifacts ready in: $ReleaseDir" -ForegroundColor Cyan
    Get-ChildItem -Path $ReleaseDir -File | Sort-Object Name | ForEach-Object {
        Write-Host ("  - {0} ({1:N2} MB)" -f $_.Name, ($_.Length / 1MB))
    }
}
finally {
    if (Test-Path $StageBase) {
        Remove-Item -Path $StageBase -Recurse -Force -ErrorAction SilentlyContinue
    }
}
