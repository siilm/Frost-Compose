param(
    [string]$OutDir = "",
    [string]$OutZip = "",
    [string[]]$BundleMods = @()
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$RepoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $RepoRoot "dist\FrostCompose-Server"
}
if ([string]::IsNullOrWhiteSpace($OutZip)) {
    $OutZip = Join-Path $RepoRoot "dist\FrostCompose-Server.zip"
}

$LauncherExe = Join-Path $RepoRoot "build\fc_launcher.exe"
$RuntimeDll  = Join-Path $RepoRoot "build\fc_runtime.dll"
$ServerExe   = Join-Path $RepoRoot "build\fc_server.exe"

foreach ($req in @($LauncherExe, $RuntimeDll, $ServerExe)) {
    if (-not (Test-Path $req)) {
        throw "Required native server artifact missing: $req (run scripts/build.ps1 first)"
    }
}

Write-Host "[package_server] Assembling zero-WPF headless server package in: $OutDir" -ForegroundColor Cyan
if (Test-Path $OutDir) {
    Remove-Item -Path $OutDir -Recurse -Force
}

$BinDir      = Join-Path $OutDir "bin"
$ModsDir     = Join-Path $OutDir "mods"
$DatapackDir = Join-Path $OutDir "datapacks-v3"
$StateDir    = Join-Path $OutDir "state"
$LogsDir     = Join-Path $OutDir "logs"

foreach ($d in @($OutDir, $BinDir, $ModsDir, $DatapackDir, $StateDir, $LogsDir)) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

# 1. Copy pure native binaries (zero WPF / zero .NET dependency)
Copy-Item -Path $LauncherExe -Destination (Join-Path $BinDir "fc_launcher.exe") -Force
Copy-Item -Path $RuntimeDll  -Destination (Join-Path $BinDir "fc_runtime.dll")  -Force
Copy-Item -Path $ServerExe   -Destination (Join-Path $BinDir "fc_server.exe")   -Force

# 2. Optionally pre-install bundled .fcmod packages via fc_launcher mod install
$BundledLauncher = Join-Path $BinDir "fc_launcher.exe"
foreach ($pkg in $BundleMods) {
    if ([string]::IsNullOrWhiteSpace($pkg)) { continue }
    $resolvedPkg = if ([System.IO.Path]::IsPathRooted($pkg)) { $pkg } else { Join-Path $RepoRoot $pkg }
    if (-not (Test-Path $resolvedPkg)) {
        throw "Bundled .fcmod package not found: $resolvedPkg"
    }
    & $BundledLauncher mod install --file $resolvedPkg --mods-dir $ModsDir
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to install bundled mod into server package: $resolvedPkg"
    }
}

if (-not (Test-Path (Join-Path $ModsDir "enabled_mods.json"))) {
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $ModsDir "enabled_mods.json"), "[]", $utf8NoBom)
}

# 3. Generate mod-agnostic server.example.json using fc_server init-config
$BundledServer = Join-Path $BinDir "fc_server.exe"
$ExampleCfg = Join-Path $OutDir "server.example.json"
& $BundledServer init-config --out $ExampleCfg --force
if ($LASTEXITCODE -ne 0) {
    throw "fc_server init-config failed with exit code $LASTEXITCODE"
}

# 4. Write concise deployment guide
$ReadmeText = @"
Frost Compose — Dedicated Server Package (Zero-WPF Native)
==========================================================

Layout:
  bin\fc_server.exe      Headless supervisor daemon (config, bounded crash restart, log rotation, control API)
  bin\fc_launcher.exe    Native launcher & CLI mod/asset manager
  bin\fc_runtime.dll     Frost Compose native runtime (ABI v4)
  datapacks-v3\          Place verified Build 5161504 Datapack v3 folder here
  mods\                  Installed .fcmod payloads (read-only at runtime) + enabled_mods.json
  logs\                  Rotating supervisor logs (outside game/datapack/mods trees)
  server.example.json    Copy to server.json and fill datapack_dir / game_assets_dir

Quick Start:
  1. Copy server.example.json -> server.json and configure datapack_dir & game_assets_dir.
  2. Manage mods without desktop UI:
       .\bin\fc_launcher.exe mod install --file <path.fcmod> --mods-dir .\mods
       .\bin\fc_launcher.exe mod list    --mods-dir .\mods --profile server
       .\bin\fc_launcher.exe mod verify  --mods-dir .\mods --profile server
  3. Validate config and start supervised dedicated server:
       .\bin\fc_server.exe validate --config .\server.json
       .\bin\fc_server.exe run      --config .\server.json
  4. Control running supervisor from another terminal:
       .\bin\fc_server.exe ctl status  --pipe \\.\pipe\FrostCompose_server_server-01
       .\bin\fc_server.exe ctl restart --pipe \\.\pipe\FrostCompose_server_server-01
       .\bin\fc_server.exe ctl stop    --pipe \\.\pipe\FrostCompose_server_server-01
       .\bin\fc_server.exe ctl ipc     --pipe \\.\pipe\FrostCompose_server_server-01 --method status --params "{}"

Note:
  - Remote TCP HTTP control API is disabled by default (control_api.tcp_enabled=false).
  - HTTP is status-only without authentication. A token also permits daemon.stop and daemon.restart.
  - Non-loopback TCP requires at least 16 token characters. Use a trusted network or TLS proxy.
  - runtime.ipc and daemon.reload_config are local pipe only. Never log or publish the token.
  - on_ready_ipc runs after mods_ready. Required failures stop the child; fix config then restart.
"@
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText((Join-Path $OutDir "README-Server.txt"), $ReadmeText, $utf8NoBom)

# 5. Verify zero WPF / .NET desktop artifacts leaked into the server package
$Forbidden = Get-ChildItem -Path $OutDir -Recurse -File | Where-Object {
    $_.Name -match '^(FrostCompose\.exe|PresentationFramework|WindowsBase|wpfgfx)'
}
if ($Forbidden) {
    throw "Server package contains forbidden desktop/WPF binaries: $(($Forbidden | ForEach-Object Name) -join ', ')"
}

# 6. Create zip archive
if (Test-Path $OutZip) {
    Remove-Item -Path $OutZip -Force
}
$zipParent = Split-Path -Parent $OutZip
if (-not (Test-Path $zipParent)) { New-Item -ItemType Directory -Force -Path $zipParent | Out-Null }
[System.IO.Compression.ZipFile]::CreateFromDirectory($OutDir, $OutZip, [System.IO.Compression.CompressionLevel]::Optimal, $false)

$zipInfo = Get-Item $OutZip
Write-Host ("[package_server] Done! Server dir: {0}" -f $OutDir) -ForegroundColor Green
Write-Host ("[package_server] Done! Server zip: {0} ({1:N2} MB)" -f $OutZip, ($zipInfo.Length / 1MB)) -ForegroundColor Green
