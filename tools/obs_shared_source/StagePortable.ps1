param(
    [string]$Workspace = 'E:\VN-Upscaler',
    [ValidatePattern('^[a-zA-Z0-9][a-zA-Z0-9_-]*$')]
    [string]$BuildName = 'obs-shared-probe',
    [ValidatePattern('^[a-zA-Z0-9][a-zA-Z0-9_.-]*$')]
    [string]$OutputName = 'OBS-VN-Shared-Source-33.0.3-x64'
)

$ErrorActionPreference = 'Stop'
$artifacts = Join-Path $Workspace 'artifacts'
$compiled = Join-Path $artifacts $BuildName
$stage = Join-Path $artifacts $OutputName
$archive = "$stage.zip"
$receiptFile = Join-Path $compiled 'build.json'
$receipt = Get-Content -LiteralPath $receiptFile -Raw | ConvertFrom-Json -AsHashtable
$moduleFile = Join-Path $compiled 'vn-shared-texture-lab.dll'
if ((Get-FileHash -LiteralPath $moduleFile -Algorithm SHA256).Hash -ne $receipt.module_sha256) {
    throw 'The module does not match its recorded build.'
}
foreach ($inputPath in $receipt.source_sha256.Keys) {
    if ((Get-FileHash -LiteralPath (Join-Path $Workspace $inputPath) -Algorithm SHA256).Hash -ne $receipt.source_sha256[$inputPath]) {
        throw "Build source has changed: $inputPath. Rebuild before staging."
    }
}
if ((Test-Path -LiteralPath $stage) -or (Test-Path -LiteralPath $archive)) {
    throw 'Choose a fresh overlay name.'
}

$plugin = Join-Path $stage 'plugins\vn-shared-texture-lab'
$data = Join-Path $plugin 'data'
$source = Join-Path $stage 'source'
[void](New-Item -ItemType Directory -Path $data -Force)
[void](New-Item -ItemType Directory -Path $source)
Copy-Item -LiteralPath $moduleFile -Destination $plugin
Copy-Item -LiteralPath $receiptFile -Destination (Join-Path $stage 'build.json')
Copy-Item -LiteralPath (Join-Path $Workspace 'LICENSE') -Destination (Join-Path $stage 'LICENSE.txt')
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'README.md') -Destination $stage
[void](New-Item -ItemType File -Path (Join-Path $stage 'portable_mode.txt'))
Set-Content -LiteralPath (Join-Path $data 'README.txt') -Encoding ascii -Value 'This module uses no standalone runtime data.'

foreach ($inputPath in $receipt.source_sha256.Keys) {
    $target = Join-Path $source $inputPath
    [void](New-Item -ItemType Directory -Path (Split-Path -Parent $target) -Force)
    Copy-Item -LiteralPath (Join-Path $Workspace $inputPath) -Destination $target
}

$checksum = Get-ChildItem -LiteralPath $stage -Recurse -File | Sort-Object FullName | ForEach-Object {
    $path = [System.IO.Path]::GetRelativePath($stage, $_.FullName).Replace('\', '/')
    $hash = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    "$hash  $path"
}
$checksum | Set-Content -LiteralPath (Join-Path $stage 'SHA256SUMS.txt') -Encoding ascii

Push-Location $stage
try {
    & 'C:\Program Files\7-Zip\7z.exe' a -tzip -mx=5 -bso0 -bsp0 $archive '.\*'
    if ($LASTEXITCODE -ne 0) { throw 'Creating the portable module overlay failed.' }
} finally {
    Pop-Location
}
& 'C:\Program Files\7-Zip\7z.exe' t -bso0 -bsp0 $archive
if ($LASTEXITCODE -ne 0) { throw 'The module archive did not pass its integrity check.' }
$archiveHash = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant()
"$archiveHash  $(Split-Path -Leaf $archive)" | Set-Content -LiteralPath "$archive.sha256" -Encoding ascii
Write-Output $archive
