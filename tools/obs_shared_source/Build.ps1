param(
    [string]$Workspace = 'E:\VN-Upscaler',
    [ValidatePattern('^[a-zA-Z0-9][a-zA-Z0-9_-]*$')]
    [string]$BuildName = 'obs-shared-probe',
    [string]$VcBin = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC\14.50.35717\bin\Hostx64\x64',
    [string]$MSBuild = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
)

$ErrorActionPreference = 'Stop'
$source = Join-Path $Workspace 'work\obs-33.0.3-source'
$sdk = Join-Path $Workspace 'work\obs-shared-module-sdk'
$runtime = Join-Path $Workspace 'work\obs-portable-33.0.3\runtime\bin\64bit\obs.dll'
$artifact = Join-Path $Workspace "artifacts\$BuildName"
$objects = Join-Path $Workspace "work\$BuildName-obj"
$listedInputs = @(
    'tools/obs_shared_source/Build.ps1',
    'tools/obs_shared_source/Manifest.cpp',
    'tools/obs_shared_source/Manifest.h',
    'tools/obs_shared_source/Module.cpp',
    'tools/obs_shared_source/ObsSharedSource.vcxproj',
    'tools/obs_shared_source/obs-imports.def',
    'src/Magpie.Core/VnSharedTexture.cpp',
    'src/Magpie.Core/VnSharedTexture.h'
)

function SourceDigests {
    $result = [ordered]@{}
    foreach ($file in $listedInputs) {
        $result[$file] = (Get-FileHash -LiteralPath (Join-Path $Workspace $file) -Algorithm SHA256).Hash
    }
    return $result
}

$commit = git -c ("safe.directory=" + $source.Replace('\', '/')) -C $source rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $commit -ne 'f2aa9ce69caa7239ef26660b5889de4f53d9880e') {
    throw 'Expected the official OBS Studio 33.0.3 source checkout.'
}
if ((Get-FileHash -LiteralPath $runtime -Algorithm SHA256).Hash -ne '4AA1EFD403D8C61A54C2E72D04C9B94DAD9D53F0D96CD5D6E61B2FC218B67F0F') {
    throw 'Expected the verified official OBS Studio 33.0.3 x64 runtime.'
}

[void](New-Item -ItemType Directory -Force $sdk)
$exports = & (Join-Path $VcBin 'dumpbin.exe') /nologo /exports $runtime
if ($LASTEXITCODE -ne 0) { throw 'Reading OBS exports failed.' }
$exports | Set-Content -LiteralPath (Join-Path $sdk 'official-obs-exports.txt') -Encoding utf8NoBOM
$definition = Join-Path $PSScriptRoot 'obs-imports.def'
$imports = Get-Content -LiteralPath $definition | Where-Object { $_ -match '^    ' } | ForEach-Object { $_.Trim() }
foreach ($name in $imports) {
    if (!($exports | Select-String -Pattern ("\s" + [regex]::Escape($name) + "\s*$"))) {
        throw "Official runtime does not export $name."
    }
}
& (Join-Path $VcBin 'lib.exe') /nologo /machine:x64 "/def:$definition" "/out:$sdk\obs.lib"
if ($LASTEXITCODE -ne 0) { throw 'Generating the verified OBS import library failed.' }

# Configure the official SDK header for a stable Windows build. The module
# uses the public API version, with paths resolved by the real libobs runtime.
$template = Get-Content -LiteralPath (Join-Path $source 'libobs\obsconfig.h.in') -Raw
$header = $template.Replace('#cmakedefine OBS_DATA_PATH "@OBS_DATA_PATH@"', '#define OBS_DATA_PATH "../../data"')
$header = $header.Replace('#cmakedefine OBS_PLUGIN_PATH "@OBS_PLUGIN_PATH@"', '#define OBS_PLUGIN_PATH "../../lib/core"')
$header = $header.Replace('#cmakedefine OBS_PLUGIN_DESTINATION "@OBS_PLUGIN_DESTINATION@"', '#define OBS_PLUGIN_DESTINATION "core"')
$header = $header.Replace('@OBS_RELEASE_CANDIDATE@', '0').Replace('@OBS_BETA@', '0')
$header = [regex]::Replace($header, '(?m)^#cmakedefine ([A-Z0-9_]+)\r?$', '/* #undef $1 */')
Set-Content -LiteralPath (Join-Path $sdk 'obsconfig.h') -Encoding utf8NoBOM -NoNewline -Value $header

$before = SourceDigests
& $MSBuild (Join-Path $PSScriptRoot 'ObsSharedSource.vcxproj') /t:Build /p:Configuration=Release /p:Platform=x64 "/p:ObsSourceDir=$source" "/p:ObsSdkDir=$sdk" "/p:ObsArtifactDir=$artifact\" "/p:ObsObjectDir=$objects\" /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$after = SourceDigests
foreach ($file in $listedInputs) {
    if ($before[$file] -ne $after[$file]) { throw "Source changed during the build: $file" }
}
$dll = Join-Path $artifact 'vn-shared-texture-lab.dll'
[ordered]@{
    obs_sdk_commit = $commit
    obs_runtime_sha256 = (Get-FileHash -LiteralPath $runtime -Algorithm SHA256).Hash
    obs_release_archive_sha256 = '18A68C325ADBDA6F6082D5281021A8D1E35A6432842800618E8690B71925C107'
    msvc = (Get-Item -LiteralPath (Join-Path $VcBin 'cl.exe')).VersionInfo.FileVersion
    windows_sdk = '10.0.26100.0'
    source_sha256 = $after
    module_sha256 = (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash
} | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $artifact 'build.json') -Encoding utf8NoBOM
exit 0
