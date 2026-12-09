param(
    [Parameter(Mandatory)][string]$ObsRuntime,
    [Parameter(Mandatory)][string]$PythonHome,
    [Parameter(Mandatory)][string]$Out
)

$ErrorActionPreference = 'Stop'
$obsPath = (Resolve-Path -LiteralPath $ObsRuntime).Path
$pythonPath = (Resolve-Path -LiteralPath $PythonHome).Path
$destination = [System.IO.Path]::GetFullPath($Out)
if ([System.IO.Path]::GetPathRoot($obsPath) -ine 'E:\' -or [System.IO.Path]::GetPathRoot($destination) -ine 'E:\') {
    throw 'Keep the portable OBS runtime and the staging directory on E.'
}
if (Test-Path -LiteralPath $destination) {
    throw "Choose a fresh staging directory: $destination"
}

$files = @(
    (Join-Path $pythonPath 'python.exe'),
    (Join-Path $pythonPath 'python314.dll'),
    (Join-Path $pythonPath 'python3.dll'),
    (Join-Path $obsPath 'bin\64bit\obs-nvenc-test.exe')
)
foreach ($file in $files) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Required staged file missing: $file" }
}
New-Item -Path $destination -ItemType Directory | Out-Null
$inventory = foreach ($file in $files) {
    $copy = Join-Path $destination ([System.IO.Path]::GetFileName($file))
    Copy-Item -LiteralPath $file -Destination $copy
    $before = (Get-FileHash -Algorithm SHA256 -LiteralPath $file).Hash
    $after = (Get-FileHash -Algorithm SHA256 -LiteralPath $copy).Hash
    if ($before -ne $after) { throw "Staged copy changed: $copy" }
    [pscustomobject]@{source = $file; staged = $copy; sha256 = $after.ToLowerInvariant()}
}
$inventory | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $destination 'inventory.json') -Encoding utf8
Write-Output (Join-Path $destination 'python.exe')
