#requires -Version 7.4
<#
.SYNOPSIS
Read-only evidence for a BF1 installation and an optional comparison executable.
.DESCRIPTION
Reports JSON to stdout. No launch, module loading, recursive asset traversal or
catalog writes. A successful inspection does not approve a host. ProcessId samples
an existing instance of either image once; missing modules do not prove absence.
#>
param(
    [Parameter(Mandatory)][string]$GameDir,
    [string]$CandidateExe,
    [ValidateRange(1, 2147483647)][int]$ProcessId
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (-not $IsWindows -or -not [Environment]::Is64BitProcess) { throw 'Use Windows x64 pwsh.' }

function Get-PlainItem([string]$Path, [bool]$Directory) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSProvider.Name -ne 'FileSystem' -or $item.PSIsContainer -ne $Directory -or
        ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Expected a regular file or directory, not a mount or redirect.'
    }
    return $item
}

function Get-ImageEvidence([IO.FileInfo]$Image) {
    $stream = $Image.OpenRead()
    try {
        $reader = [System.Reflection.PortableExecutable.PEReader]::new($stream, 'LeaveOpen')
        try {
            $headers = $reader.PEHeaders
            $flags = $headers.CoffHeader.Characteristics
            if ($headers.CoffHeader.Machine -ne 'Amd64' -or $headers.PEHeader.Magic -ne 'PE32Plus' -or
                -not ($flags -band 2) -or ($flags -band 0x2000)) { throw 'Expected an x64 PE executable.' }
            $stamp = '0x{0:X8}' -f $headers.CoffHeader.TimeDateStamp
        } finally { $reader.Dispose() }
        $stream.Position = 0
        $hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream)).ToLowerInvariant()
        $signature = Get-AuthenticodeSignature -LiteralPath $Image.FullName
        return [ordered]@{
            file = $Image.Name
            bytes = $stream.Length
            sha256 = $hash
            pe_timestamp = $stamp
            authenticode = $signature.Status.ToString()
            adjacent_files = @(foreach ($name in 'dbdata.dll','2042LSX.dll','dinput8.dll','fc_runtime.dll') {
                if (Test-Path -LiteralPath (Join-Path $Image.DirectoryName $name) -PathType Leaf) { $name }
            })
        }
    } finally { $stream.Dispose() }
}

$root = (Get-PlainItem $GameDir $true).FullName
foreach ($name in 'Core','Data','Patch') { $null = Get-PlainItem (Join-Path $root $name) $true }
$version = Get-PlainItem (Join-Path $root 'version.json') $false
if ($version.Length -gt 65536) { throw 'Oversized version.json.' }
$doc = [Text.Json.JsonDocument]::Parse([IO.File]::ReadAllText($version.FullName))
try {
    $buildFields = @($doc.RootElement.EnumerateObject() | Where-Object Name -EQ 'build')
    if ($buildFields.Count -ne 1 -or $buildFields[0].Name -cne 'build' -or
        $buildFields[0].Value.ValueKind -ne 'String' -or $buildFields[0].Value.GetString() -notmatch '\A[0-9]+\z') {
        throw 'Expected one numeric string build in version.json.'
    }
    $build = $buildFields[0].Value.GetString()
} finally { $doc.Dispose() }

$images = [ordered]@{ installed = Get-PlainItem (Join-Path $root 'bf1.exe') $false }
if ($CandidateExe) { $images.candidate = Get-PlainItem $CandidateExe $false }
$report = [ordered]@{ captured_utc = [datetime]::UtcNow.ToString('o'); asset_build = $build }
foreach ($key in $images.Keys) { $report[$key] = Get-ImageEvidence $images[$key] }
if ($CandidateExe) { $report.same_image = $report.installed.sha256 -eq $report.candidate.sha256 }

if ($PSBoundParameters.ContainsKey('ProcessId')) {
    $process = Get-Process -Id $ProcessId
    try {
        $started = $process.StartTime.ToUniversalTime()
        $path = $process.MainModule.FileName
        $role = @($images.Keys | Where-Object { $images[$_].FullName -eq $path })
        if ($role.Count -ne 1) { throw 'Process image must match exactly one inspected path.' }
        $names = @($process.Modules | ForEach-Object ModuleName | Sort-Object -Unique)
        if ($process.HasExited -or $names.Count -eq 0) { throw 'No live module snapshot available.' }
        $report.process = [ordered]@{
            image = $role[0]; pid = $ProcessId; start_utc = $started.ToString('o'); modules = $names
        }
    } finally { $process.Dispose() }
}
$report | ConvertTo-Json -Depth 5
