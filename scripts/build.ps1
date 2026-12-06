param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Release",
    [switch]$Clean,
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RepoRoot "build"
$ObjDir   = Join-Path $BuildDir "obj"

$MsysBin = "C:\msys64\ucrt64\bin"
$Gxx     = Join-Path $MsysBin "g++.exe"
$Gcc     = Join-Path $MsysBin "gcc.exe"
$Objdump = Join-Path $MsysBin "objdump.exe"

if (-not (Test-Path $Gxx)) {
    throw "MSYS2 UCRT64 g++ not found at: $Gxx"
}

if ($Clean -and (Test-Path $BuildDir)) {
    Remove-Item -Recurse -Force $BuildDir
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

Write-Host "[1/6] Compiling C11 ABI verification for runtime/sdk/fc_sdk.h..."
$SdkCheckSrc = Join-Path $RepoRoot "tests\sdk_c11_check.c"
$SdkCheckObj = Join-Path $ObjDir "sdk_c11_check.o"
Invoke-Tool $Gcc @("-std=c11", "-m64", "-Wall", "-Wextra", "-Werror", "-I$RepoRoot\runtime", "-c", $SdkCheckSrc, "-o", $SdkCheckObj)

Write-Host "[2/6] Compiling runtime/core (engine-agnostic)..."
$CoreSources = @(
    "runtime\core\log.cpp",
    "runtime\core\memory.cpp",
    "runtime\core\pe_info.cpp",
    "runtime\core\pattern_scanner.cpp",
    "runtime\core\hook_hub.cpp",
    "runtime\core\vtable_hook.cpp",
    "runtime\core\ipc_server.cpp",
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

Write-Host "[3/6] Compiling runtime/bf1 (BF1 RTTI, World, Factory, Assets & Camera layers)..."
$Bf1Sources = @(
    "runtime\bf1\typeinfo\typeinfo_scanner.cpp",
    "runtime\bf1\world\world_service.cpp",
    "runtime\bf1\factory\world_composer.cpp",
    "runtime\bf1\assets\asset_composer.cpp",
    "runtime\bf1\camera\camera_controller.cpp"
)
$Bf1Objs = @()
foreach ($src in $Bf1Sources) {
    $fullSrc = Join-Path $RepoRoot $src
    $objName = ($src -replace '[\\/]', '_') + ".o"
    $fullObj = Join-Path $ObjDir $objName
    Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", "-c", $fullSrc, "-o", $fullObj))
    $Bf1Objs += $fullObj
}

Write-Host "[4/6] Building build\fc_runtime.dll..."
$RuntimeSources = @(
    "runtime\runtime_host.cpp",
    "runtime\dllmain.cpp"
)
$RuntimeObjs = @()
foreach ($src in $RuntimeSources) {
    $fullSrc = Join-Path $RepoRoot $src
    $objName = ($src -replace '[\\/]', '_') + ".o"
    $fullObj = Join-Path $ObjDir $objName
    Invoke-Tool $Gxx ($CommonCxxFlags + @("-DFC_RUNTIME_EXPORTS", "-I$RepoRoot\runtime", "-c", $fullSrc, "-o", $fullObj))
    $RuntimeObjs += $fullObj
}
$RuntimeDll = Join-Path $BuildDir "fc_runtime.dll"
Invoke-Tool $Gxx (@("-shared", "-m64") + $CoreObjs + $Bf1Objs + $RuntimeObjs + $StaticLinkFlags + @("-lbcrypt", "-lpsapi", "-luser32", "-o", $RuntimeDll))

Write-Host "[5/6] Building build\fc_launcher.exe..."
$LauncherSrc = Join-Path $RepoRoot "launcher\main.cpp"
$LauncherExe = Join-Path $BuildDir "fc_launcher.exe"
$ConflictSolverObj = Join-Path $ObjDir "runtime_core_conflict_solver.cpp.o"
Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", $LauncherSrc, $ConflictSolverObj) + $StaticLinkFlags + @("-lbcrypt", "-o", $LauncherExe))

Write-Host "[6/6] Building test binaries..."
$TestExe = Join-Path $BuildDir "fc_core_tests.exe"
$TestSrc = Join-Path $RepoRoot "tests\core_tests.cpp"
Invoke-Tool $Gxx ($CommonCxxFlags + @("-I$RepoRoot\runtime", $TestSrc) + $CoreObjs + $Bf1Objs + $StaticLinkFlags + @("-lbcrypt", "-lpsapi", "-luser32", "-o", $TestExe))

$DummyExe = Join-Path $BuildDir "fc_dummy_host.exe"
$DummySrc = Join-Path $RepoRoot "tests\dummy_host.cpp"
Invoke-Tool $Gxx ($CommonCxxFlags + @($DummySrc) + $StaticLinkFlags + @("-o", $DummyExe))

Write-Host "Verifying fc_runtime.dll import table (must have zero MSYS2 DLL dependencies)..."
$Imports = & $Objdump -p $RuntimeDll | Select-String -Pattern "DLL Name:"
$Imports | ForEach-Object { Write-Host "  $($_.Line.Trim())" }
$BadImports = $Imports | Where-Object { $_.Line -match "libstdc\+\+|libgcc|libwinpthread|msys-" }
if ($BadImports) {
    throw "fc_runtime.dll has forbidden non-system DLL dependencies: $($BadImports -join ', ')"
}

if (-not $SkipTests) {
    Write-Host "Running unit tests..."
    Invoke-Tool $TestExe @()
}

Write-Host "Build complete: $BuildDir"
