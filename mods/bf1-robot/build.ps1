param(
    [string]$Gcc = "C:\msys64\ucrt64\bin\gcc.exe",
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"

$ModRoot = $PSScriptRoot
$SrcDir = Join-Path $ModRoot "src"
$RepoRoot = Resolve-Path (Join-Path $ModRoot "..\..")
$RuntimeInc = Join-Path $RepoRoot "runtime"
$OutDll = Join-Path $ModRoot "fc_mod_director.dll"

if (-not (Test-Path -LiteralPath $Gcc)) {
    $cand = Get-Command gcc -ErrorAction SilentlyContinue
    if ($cand) { $Gcc = $cand.Source } else { throw "gcc not found: $Gcc" }
}
$Gcc = (Resolve-Path -LiteralPath $Gcc).Path
$binDir = Split-Path -Parent $Gcc
if (($env:PATH -split ';') -notcontains $binDir) {
    $env:PATH = "$binDir;$env:PATH"
}
$Objdump = Join-Path $binDir "objdump.exe"

$Sources = @(
    "fc_mod_entry.c",
    "patcher.c",
    "hook_util.c",
    "feat_spot.c",
    "feat_vehicle.c",
    "feat_ops.c",
    "feat_v35.c",
    "feat_kit.c",
    "feat_revive.c",
    "feat_grenade.c",
    "feat_squad.c",
    "feat_commands.c",
    "feat_combat.c",
    "feat_director.c",
    "repair.S"
)

Push-Location $SrcDir
try {
    Write-Host "[bf1-robot] Building $OutDll ..." -ForegroundColor Cyan
    & $Gcc -O2 -Wall -Wextra -Wno-cast-function-type -shared -static -static-libgcc "-mcrtdll=ucrtbase" "-I$RuntimeInc" "-I$SrcDir" -o $OutDll @Sources
    if ($LASTEXITCODE -ne 0) { throw "gcc exited with $LASTEXITCODE" }

    $pe = & $Objdump -p $OutDll
    if ($LASTEXITCODE -ne 0) { throw "objdump exited with $LASTEXITCODE" }

    $deps = @($pe | Select-String 'DLL Name:\s*(\S+)$' | ForEach-Object { $_.Matches[0].Groups[1].Value })
    $expectedDeps = @('KERNEL32.dll', 'ucrtbase.dll')
    if ($deps.Count -ne 2 -or (Compare-Object @($deps | Sort-Object) @($expectedDeps | Sort-Object))) {
        throw "Unexpected DLL imports in fc_mod_director.dll: $($deps -join ', ')"
    }

    $peText = $pe -join "`n"
    foreach ($exp in @('fc_mod_init', 'fc_mod_shutdown')) {
        if ($peText -notmatch $exp) {
            throw "Missing required C-ABI export: $exp"
        }
    }
    Write-Host "[bf1-robot] Built OK: $OutDll (imports: $($deps -join ', '))" -ForegroundColor Green

    if (-not $SkipTests) {
        $suites = @(
            @{ Name = "repair_scenarios"; Sources = @("tests\repair_scenarios.c", "hook_util.c", "feat_vehicle.c", "feat_ops.c", "feat_v35.c", "repair.S") },
            @{ Name = "test_hook_util"; Sources = @("tests\test_hook_util.c", "hook_util.c", "patcher.c", "feat_spot.c", "feat_vehicle.c", "feat_ops.c", "feat_v35.c", "feat_kit.c", "feat_revive.c", "feat_grenade.c", "feat_squad.c", "feat_commands.c", "feat_combat.c", "feat_director.c", "repair.S") },
            @{ Name = "test_director_batch1"; Sources = @("tests\test_director_batch1.c", "hook_util.c", "feat_kit.c", "feat_revive.c", "feat_grenade.c", "feat_squad.c", "feat_commands.c", "feat_combat.c", "feat_director.c") },
            @{ Name = "test_director_batch2"; Sources = @("tests\test_director_batch2.c", "hook_util.c", "feat_kit.c", "feat_revive.c", "feat_grenade.c", "feat_squad.c", "feat_commands.c", "feat_combat.c", "feat_director.c") },
            @{ Name = "test_director_batch3"; Sources = @("tests\test_director_batch3.c", "hook_util.c", "feat_kit.c", "feat_revive.c", "feat_grenade.c", "feat_squad.c", "feat_commands.c", "feat_combat.c", "feat_director.c") },
            @{ Name = "test_director_batch4"; Sources = @("tests\test_director_batch4.c", "hook_util.c", "feat_kit.c", "feat_revive.c", "feat_grenade.c", "feat_squad.c", "feat_commands.c", "feat_combat.c", "feat_director.c") }
        )
        foreach ($suite in $suites) {
            $exe = Join-Path $env:TEMP ("fc_bf1robot_" + $suite.Name + ".exe")
            & $Gcc -O2 -Wall -Wextra -Wno-cast-function-type -I. @($suite.Sources) -o $exe
            if ($LASTEXITCODE -ne 0) { throw "Test compile failed for $($suite.Name)" }
            try {
                Write-Host "[bf1-robot] Running $($suite.Name)..." -ForegroundColor Cyan
                & $exe
                if ($LASTEXITCODE -ne 0) { throw "Test failed for $($suite.Name) (exit $LASTEXITCODE)" }
            } finally {
                Remove-Item $exe -Force -ErrorAction SilentlyContinue
            }
        }
        Write-Host "[bf1-robot] ALL C TESTS PASSED ($($suites.Count) suites)" -ForegroundColor Green
    }
} finally {
    Pop-Location
}
