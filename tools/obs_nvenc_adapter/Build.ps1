param(
    [string]$ProjectRoot = 'E:\VN-Upscaler',
    [ValidatePattern('^[a-zA-Z0-9][a-zA-Z0-9_-]*$')]
    [string]$BuildName = 'obs-nvenc-match-adapter',
    [string]$VcBin = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC\14.50.35717\bin\Hostx64\x64',
    [string]$MSBuild = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe'
)

$ErrorActionPreference = 'Stop'
$projectPath = (Resolve-Path -LiteralPath $ProjectRoot).Path
if ([System.IO.Path]::GetPathRoot($projectPath) -ine 'E:\') { throw 'Keep all build inputs and products on E.' }

$obs = Join-Path $projectPath 'work\obs-33.0.3-source'
$obsBin = Join-Path $projectPath 'work\obs-portable-33.0.3\runtime\bin\64bit'
$headers = Join-Path $projectPath 'work\nv-codec-headers-13.0.19.0'
$working = Join-Path $projectPath "work\$BuildName"
$artifacts = Join-Path $projectPath "artifacts\$BuildName"
$sdk = Join-Path $working 'sdk'
$src = Join-Path $working 'source'
$nvSrc = Join-Path $working 'nv-codec-headers'
$patch = Join-Path $PSScriptRoot 'obs-f2aa9ce-match-render-adapter.patch'
$project = Join-Path $PSScriptRoot 'ObsNvencAdapter.vcxproj'
$obsCommit = 'f2aa9ce69caa7239ef26660b5889de4f53d9880e'
$nvCommit = 'e844e5b26f46bb77479f063029595293aa8f812d'
$obsHash = '4AA1EFD403D8C61A54C2E72D04C9B94DAD9D53F0D96CD5D6E61B2FC218B67F0F'

function Sha256([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Copy-PinnedSource([string]$Repository, [string]$Commit, [string]$Output, [string[]]$Paths) {
    $safe = 'safe.directory=' + $Repository.Replace('\', '/')
    if ((git -c $safe -C $Repository rev-parse HEAD) -ne $Commit -or $LASTEXITCODE -ne 0) {
        throw "Expected the exact pinned source checkout at $Repository"
    }
    $archive = "$Output.zip"
    git -c $safe -C $Repository archive --format=zip "--output=$archive" $Commit -- @Paths
    if ($LASTEXITCODE -ne 0) { throw "Could not archive pinned source $Commit" }
    Expand-Archive -LiteralPath $archive -DestinationPath $Output
    return Sha256 $archive
}

function Make-ImportLibrary([string]$DllName) {
    $dll = Join-Path $obsBin "$DllName.dll"
    $exports = & (Join-Path $VcBin 'dumpbin.exe') /nologo /exports $dll
    if ($LASTEXITCODE -ne 0) { throw "Cannot read exports from $DllName.dll" }
    $names = foreach ($line in $exports) {
        if ($line -match '^\s+\d+\s+[\dA-Fa-f]+\s+[\dA-Fa-f]+\s+(?<Name>[A-Za-z_][\w]*)(?:\s+=\s+.+)?\s*$') {
            $Matches.Name
        }
    }
    if (@($names).Count -lt 10) { throw "Too few exports found in $DllName.dll" }
    $def = Join-Path $sdk "$DllName.def"
    @("LIBRARY $DllName.dll", 'EXPORTS') + @($names | ForEach-Object { "    $_" }) |
        Set-Content -LiteralPath $def -Encoding ascii
    $libOutput = & (Join-Path $VcBin 'lib.exe') /nologo /machine:x64 "/def:$def" "/out:$sdk\$DllName.lib"
    if ($LASTEXITCODE -ne 0) { throw "Cannot generate the $DllName import library" }
    $libOutput | ForEach-Object { Write-Host $_ }
    return Sha256 $dll
}

if ((Sha256 (Join-Path $obsBin 'obs.dll')) -ine $obsHash) { throw 'Expected official portable OBS 33.0.3.' }
foreach ($dir in @($working, $artifacts)) {
    if (Test-Path -LiteralPath $dir) { throw "Choose a fresh build name. Path already exists at $dir" }
}
New-Item -Path $working,$artifacts,$sdk -ItemType Directory | Out-Null
$patchHash = Sha256 $patch
$projectHash = Sha256 $project
$sourceArchive = Copy-PinnedSource $obs $obsCommit $src @('plugins/obs-nvenc', 'shared/opts-parser', 'libobs', 'deps/w32-pthreads', 'COPYING')
$headerArchive = Copy-PinnedSource $headers $nvCommit $nvSrc @('include', 'README')
Push-Location -LiteralPath $src
try {
    git apply --check $patch
    if ($LASTEXITCODE -ne 0) { throw 'Adapter patch did not apply to the pinned OBS source' }
    git apply $patch
    if ($LASTEXITCODE -ne 0) { throw 'Could not apply the adapter patch to the isolated build' }
} finally {
    Pop-Location
}

$libobs = Make-ImportLibrary 'obs'
$pthreads = Make-ImportLibrary 'w32-pthreads'
$upstreamSdk = Get-Content -Raw -LiteralPath (Join-Path $src 'libobs\obsconfig.h.in')
$sdkHeader = $upstreamSdk.Replace('#cmakedefine OBS_DATA_PATH "@OBS_DATA_PATH@"', '#define OBS_DATA_PATH "../../data"')
$sdkHeader = $sdkHeader.Replace('#cmakedefine OBS_PLUGIN_PATH "@OBS_PLUGIN_PATH@"', '#define OBS_PLUGIN_PATH "../../lib/core"')
$sdkHeader = $sdkHeader.Replace('#cmakedefine OBS_PLUGIN_DESTINATION "@OBS_PLUGIN_DESTINATION@"', '#define OBS_PLUGIN_DESTINATION "core"')
$sdkHeader = [regex]::Replace($sdkHeader, '(?m)^#cmakedefine ([A-Z0-9_]+)\r?$', '/* #undef $1 */')
$sdkHeader.Replace('@OBS_RELEASE_CANDIDATE@', '0').Replace('@OBS_BETA@', '0') |
    Set-Content -LiteralPath (Join-Path $sdk 'obsconfig.h') -Encoding utf8NoBOM

$tempDir = Join-Path $working 'tmp'
New-Item -Path $tempDir -ItemType Directory | Out-Null
$previousTemp = $env:TEMP
$previousTmp = $env:TMP
try {
    $env:TEMP = $tempDir
    $env:TMP = $tempDir
    & $MSBuild $project /t:Build /p:Configuration=Release /p:Platform=x64 /p:TrackFileAccess=false `
        "/p:ObsLabSource=$src" "/p:NvHeaders=$nvSrc" "/p:ObsLabWork=$working" "/p:ObsLabArtifact=$artifacts" /nologo /v:minimal
    if ($LASTEXITCODE -ne 0) { throw 'Isolated NVENC module build failed' }
} finally {
    $env:TEMP = $previousTemp
    $env:TMP = $previousTmp
}

if ($patchHash -ne (Sha256 $patch) -or $projectHash -ne (Sha256 $project)) { throw 'Build input changed during the compilation' }
$module = Join-Path $artifacts 'obs-nvenc.dll'
[ordered]@{
    obs_commit = $obsCommit
    obs_source_archive_sha256 = $sourceArchive
    nv_codec_headers_commit = $nvCommit
    nv_codec_headers_archive_sha256 = $headerArchive
    core_sha256 = $libobs
    w32_pthreads_sha256 = $pthreads
    diff_sha256 = $patchHash
    msbuild_project_sha256 = $projectHash
    dll_sha256 = Sha256 $module
} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $artifacts 'build.json') -Encoding utf8NoBOM
Write-Output $module
