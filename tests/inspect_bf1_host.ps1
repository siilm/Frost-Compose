#requires -Version 7.4
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repo = Split-Path -Parent $PSScriptRoot
$inspect = Join-Path $repo 'scripts/inspect_bf1_host.ps1'
$dummy = Join-Path $repo 'build/fc_dummy_host.exe'
$root = Join-Path $repo ('build/fixture ' + [guid]::NewGuid().ToString('N'))
$version = Join-Path $root 'version.json'
$exe = Join-Path $root 'bf1.exe'
$other = Join-Path $root 'comparison.exe'

function Expect-Rejection([scriptblock]$Action, [string]$Pattern) {
    try { $null = & $Action } catch {
        if ($_.Exception.Message -match $Pattern) { return }
        throw
    }
    throw "Expected rejection: $Pattern"
}

$null = New-Item -ItemType Directory -Path $root
try {
    foreach ($name in 'Core','Data','Patch') { $null = New-Item -ItemType Directory -Path (Join-Path $root $name) }
    Copy-Item -LiteralPath $dummy -Destination $exe
    Copy-Item -LiteralPath $dummy -Destination $other
    foreach ($bad in '{"build":1}', '{"build":"1","build":"2"}', '{"build":" 1"}', '{}') {
        Set-Content -LiteralPath $version -Value $bad
        Expect-Rejection { & $inspect -GameDir $root } 'numeric string build'
    }
    Set-Content -LiteralPath $version -Value '{"build":"12345"}'
    $report = & $inspect -GameDir $root -CandidateExe $other | ConvertFrom-Json
    if (-not $report.same_image -or $report.asset_build -cne '12345' -or
        $report.installed.sha256 -ne (Get-FileHash -LiteralPath $dummy).Hash) { throw 'Bad baseline.' }
    $bytes = [IO.File]::ReadAllBytes($other)
    $bytes[-1] = $bytes[-1] -bxor 1
    [IO.File]::WriteAllBytes($other, $bytes)
    $report = & $inspect -GameDir $root -CandidateExe $other | ConvertFrom-Json
    if ($report.same_image -or $report.installed.bytes -ne $report.candidate.bytes -or
        $report.installed.pe_timestamp -ne $report.candidate.pe_timestamp) { throw 'Missed same-size replacement.' }
    Expect-Rejection { & $inspect -GameDir $root -ProcessId $PID } 'match exactly one'
    $self = [Environment]::ProcessPath
    $json = & $inspect -GameDir $root -CandidateExe $self -ProcessId $PID
    $live = ($json | ConvertFrom-Json).process
    if ($live.image -ne 'candidate' -or $live.pid -ne $PID -or
        $live.modules -notcontains [IO.Path]::GetFileName($self) -or $json.Contains('fixture ')) {
        throw 'Invalid process snapshot.'
    }
    Remove-Item -LiteralPath (Join-Path $root 'Patch')
    Expect-Rejection { & $inspect -GameDir $root } 'Patch'
    Write-Host 'BF1 host inspection: PASS'
} finally { Remove-Item -LiteralPath $root -Recurse -Force }
