param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Release",
    [string]$MsysBin = "",
    [string]$Version = "",
    [switch]$Clean,
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RepoRoot "build"
$ObjDir   = Join-Path $BuildDir "obj"

if ([string]::IsNullOrWhiteSpace($MsysBin)) {
    if (-not [string]::IsNullOrWhiteSpace($env:FC_MSYS_BIN)) {
        $MsysBin = $env:FC_MSYS_BIN
    } elseif (Test-Path "C:\msys64\ucrt64\bin\g++.exe") {
        $MsysBin = "C:\msys64\ucrt64\bin"
    } else {
        $gxxCmd = Get-Command "g++.exe" -ErrorAction SilentlyContinue
        if ($null -ne $gxxCmd) {
            $MsysBin = Split-Path -Parent $gxxCmd.Source
        }
    }
}

$Gxx     = if ([string]::IsNullOrWhiteSpace($MsysBin)) { "" } else { Join-Path $MsysBin "g++.exe" }
$Gcc     = if ([string]::IsNullOrWhiteSpace($MsysBin)) { "" } else { Join-Path $MsysBin "gcc.exe" }
$Objdump = if ([string]::IsNullOrWhiteSpace($MsysBin)) { "" } else { Join-Path $MsysBin "objdump.exe" }

if ([string]::IsNullOrWhiteSpace($Gxx) -or -not (Test-Path $Gxx)) {
    throw "MSYS2 UCRT64 g++ not found. Set -MsysBin, `$env:FC_MSYS_BIN, or ensure g++.exe is on PATH."
}

if ($Clean) {
    if (Test-Path $ObjDir) {
        Remove-Item -Recurse -Force $ObjDir
    }
    foreach ($art in @("fc_runtime.dll", "fc_launcher.exe", "fc_server.exe", "fc_core_tests.exe", "fc_dummy_host.exe")) {
        $p = Join-Path $BuildDir $art
        if (Test-Path $p) {
            Remove-Item -Force $p
        }
    }
}

New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
New-Item -ItemType Directory -Force -Path $ObjDir   | Out-Null

$OptFlags = if ($Config -eq "Debug") { @("-O0", "-g") } else { @("-O2", "-DNDEBUG") }
$CommonCxxFlags = @(
    "-std=c++20",
    "-m64",
    "-DUNICODE",
    "-D_UNICODE",
    "-DWIN32_LEAN_AND_MEAN",
    "-DNOMINMAX",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wno-missing-field-initializers"
) + $OptFlags

$StaticLinkFlags = @(
    "-static-libgcc",
    "-static-libstdc++",
    "-Wl,-Bstatic",
    "-lstdc++",
    "-lwinpthread",
    "-Wl,-Bdynamic"
)

function Invoke-Tool {
    param([string]$Exe, [string[]]$ToolArgs)
    & $Exe @ToolArgs
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed ($LASTEXITCODE): $Exe $($ToolArgs -join ' ')"
    }
}

Write-Host "[1/7] Compiling C11 ABI verification for runtime/sdk/fc_sdk.h..."
$SdkCheckSrc = Join-Path $RepoRoot "tests\sdk_c11_check.c"
$SdkCheckObj = Join-Path $ObjDir "sdk_c11_check.o"
Invoke-Tool $Gcc @("-std=c11", "-m64", "-Wall", "-Wextra", "-Werror", "-I$RepoRoot\runtime", "-c", $SdkCheckSrc, "-o", $SdkCheckObj)

Write-Host "[2/7] Compiling runtime/core (engine-agnostic)..."
$CoreSources = @(
    "runtime\core\log.cpp",
    "runtime\core\datapack.cpp",
    "runtime\core\memory.cpp",
    "runtime\core\pe_info.cpp",
    "runtime\core\pattern_scanner.cpp",
    "runtime\core\hook_hub.cpp",
    "runtime\core\vtable_hook.cpp",
    "runtime\core\ipc_server.cpp",
    "runtime\core\mod_audit.cpp",
    "runtime\core\mod_manager.cpp",
    "runtime\core\mod_state.cpp",
    "runtime\core\external_asset.cpp",
    "runtime\core\conflict_solver.cpp",
    "runtime\core\inline_hook.cpp",
    "runtime\core\resource_registry.cpp"
)
$CoreObjs = @()
foreach ($src in $CoreSources) {
    $fullSrc = Join-Path $RepoRoot $src
    $objName = ($src -replace '[\\/]', '_') + ".o"
    $fullObj = Join-Path $ObjDir $objName
    Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", "-c", $fullSrc, "-o", $fullObj))
    $CoreObjs += $fullObj
}

Write-Host "[3/7] Compiling runtime/bf1 (BF1 RTTI, Settings, World, Factory, Assets, Tick & Camera layers)..."
$Bf1Sources = @(
    "runtime\bf1\typeinfo\typeinfo_scanner.cpp",
    "runtime\bf1\settings\settings_service.cpp",
    "runtime\bf1\world\world_service.cpp",
    "runtime\bf1\factory\world_composer.cpp",
    "runtime\bf1\assets\asset_composer.cpp",
    "runtime\bf1\tick\engine_tick_pump.cpp",
    "runtime\bf1\camera\camera_controller.cpp",
    "runtime\bf1\lsx\lsx_crypto.cpp",
    "runtime\bf1\lsx\native_lsx_server.cpp",
    "runtime\bf1\lsx\offline_bootstrap.cpp",
    "runtime\bf1\dedicated\dedicated_bootstrap.cpp"
)
$Bf1Objs = @()
foreach ($src in $Bf1Sources) {
    $fullSrc = Join-Path $RepoRoot $src
    $objName = ($src -replace '[\\/]', '_') + ".o"
    $fullObj = Join-Path $ObjDir $objName
    Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", "-c", $fullSrc, "-o", $fullObj))
    $Bf1Objs += $fullObj
}

Write-Host "[4/7] Building build\fc_runtime.dll..."
$RuntimeSources = @(
    "runtime\runtime_host.cpp",
    "runtime\dllmain.cpp"
)
$RuntimeDefines = @("-DFC_RUNTIME_EXPORTS", "-I$RepoRoot\runtime")
if (-not [string]::IsNullOrWhiteSpace($Version)) {
    $RuntimeDefines += "-DFC_RUNTIME_VERSION_RAW=$Version"
}
$RuntimeObjs = @()
foreach ($src in $RuntimeSources) {
    $fullSrc = Join-Path $RepoRoot $src
    $objName = ($src -replace '[\\/]', '_') + ".o"
    $fullObj = Join-Path $ObjDir $objName
    Invoke-Tool $Gxx ($CommonCxxFlags + $RuntimeDefines + @("-c", $fullSrc, "-o", $fullObj))
    $RuntimeObjs += $fullObj
}
$RuntimeDll = Join-Path $BuildDir "fc_runtime.dll"
Invoke-Tool $Gxx (@("-shared", "-m64") + $CoreObjs + $Bf1Objs + $RuntimeObjs + $StaticLinkFlags + @("-lbcrypt", "-lpsapi", "-luser32", "-lws2_32", "-ladvapi32", "-lshell32", "-lole32", "-luuid", "-o", $RuntimeDll))

Write-Host "[5/7] Building build\fc_launcher.exe..."
$LauncherSrc = Join-Path $RepoRoot "launcher\main.cpp"
$LauncherExe = Join-Path $BuildDir "fc_launcher.exe"
$ConflictSolverObj = Join-Path $ObjDir "runtime_core_conflict_solver.cpp.o"
$ModAuditObj = Join-Path $ObjDir "runtime_core_mod_audit.cpp.o"
$ModManagerObj = Join-Path $ObjDir "runtime_core_mod_manager.cpp.o"
$ModStateObj = Join-Path $ObjDir "runtime_core_mod_state.cpp.o"
$ExternalAssetObj = Join-Path $ObjDir "runtime_core_external_asset.cpp.o"
Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", $LauncherSrc, $ConflictSolverObj, $ModAuditObj, $ModManagerObj, $ModStateObj, $ExternalAssetObj, (Join-Path $ObjDir "runtime_core_datapack.cpp.o")) + $StaticLinkFlags + @("-lbcrypt", "-lshell32", "-lole32", "-luuid", "-o", $LauncherExe))

Write-Host "[6/7] Building build\fc_server.exe (headless supervisor, zero WPF)..."
$ServerCoreSrc = Join-Path $RepoRoot "server\server_core.cpp"
$ServerCoreObj = Join-Path $ObjDir "server_server_core.cpp.o"
Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", "-I$RepoRoot\server", "-c", $ServerCoreSrc, "-o", $ServerCoreObj))
$ServerMainSrc = Join-Path $RepoRoot "server\main.cpp"
$ServerExe = Join-Path $BuildDir "fc_server.exe"
Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", "-I$RepoRoot\server", $ServerMainSrc, $ServerCoreObj) + $StaticLinkFlags + @("-lws2_32", "-lshell32", "-lole32", "-luuid", "-o", $ServerExe))

Write-Host "[7/7] Building test binaries..."
$TestExe = Join-Path $BuildDir "fc_core_tests.exe"
$TestSrc = Join-Path $RepoRoot "tests\core_tests.cpp"
Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", "-I$RepoRoot\server", $TestSrc, $ServerCoreObj) + $CoreObjs + $Bf1Objs + $StaticLinkFlags + @("-lbcrypt", "-lpsapi", "-luser32", "-lws2_32", "-ladvapi32", "-lshell32", "-lole32", "-luuid", "-o", $TestExe))

$DummyExe = Join-Path $BuildDir "fc_dummy_host.exe"
$DummySrc = Join-Path $RepoRoot "tests\dummy_host.cpp"
Invoke-Tool $Gxx ($CommonCxxFlags + @($DummySrc) + $StaticLinkFlags + @("-luser32", "-o", $DummyExe))

Write-Host "Verifying native binaries import table (must have zero MSYS2 DLL dependencies)..."
foreach ($bin in @($RuntimeDll, $LauncherExe, $ServerExe)) {
    $Imports = & $Objdump -p $bin | Select-String -Pattern "DLL Name:"
    if ($bin -eq $RuntimeDll) {
        $Imports | ForEach-Object { Write-Host "  $($_.Line.Trim())" }
    }
    $BadImports = $Imports | Where-Object { $_.Line -match "libstdc\+\+|libgcc|libwinpthread|msys-" }
    if ($BadImports) {
        throw "$(Split-Path -Leaf $bin) has forbidden non-system DLL dependencies: $($BadImports -join ', ')"
    }
}

if (-not $SkipTests) {
    Write-Host "Running unit tests..."
    Invoke-Tool $TestExe @()
}

Write-Host "Build complete: $BuildDir"
