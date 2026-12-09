param(
    [string]$Workspace = 'E:\VN-Upscaler',
    [ValidatePattern('^[a-zA-Z0-9][a-zA-Z0-9_-]*$')]
    [string]$StageName = 'obs-vn-portable-ui-lab'
)

$ErrorActionPreference = 'Stop'
$official = Join-Path $Workspace 'work\obs-portable-33.0.3\runtime'
$overlay = Join-Path $Workspace 'artifacts\OBS-VN-Shared-Source-33.0.3-x64-r2'
$destination = Join-Path $Workspace "work\$StageName"
$officialHashes = @{
    'obs.dll' = '4AA1EFD403D8C61A54C2E72D04C9B94DAD9D53F0D96CD5D6E61B2FC218B67F0F'
    'obs64.exe' = '800924D5A9300FF6F0DE227CD870BBAC86790AF5E93899D6740928E2013A359B'
    'libobs-d3d11.dll' = '7A7BC8E5B34FA025C39FB371C3F14B2A10EA40D146BB40D220AFECE685421AFF'
}
$expectedModule = '890C2F5CB4A219644673E15E9D3BC6ED5B3435FE407B266882140F47E68CFCC8'
$modulePath = 'plugins\vn-shared-texture-lab\vn-shared-texture-lab.dll'
foreach ($leaf in $officialHashes.Keys) {
    if ((Get-FileHash -LiteralPath "$official\bin\64bit\$leaf").Hash -ne $officialHashes[$leaf]) {
        throw "Unexpected OBS Studio 33.0.3 runtime at $leaf."
    }
}
if ((Get-FileHash -LiteralPath (Join-Path $overlay $modulePath)).Hash -ne $expectedModule) {
    throw 'Expected the verified r2 shared texture module.'
}
if (Test-Path -LiteralPath $destination) {
    throw 'Choose a fresh lab directory.'
}

$config = Join-Path $destination 'config\obs-studio'
[void](New-Item -ItemType Directory -Path $config -Force)
[void](New-Item -ItemType Directory -Path (Join-Path $destination 'core'))
Copy-Item -LiteralPath "$official\bin", "$official\data", "$overlay\plugins", "$overlay\portable_mode.txt" -Destination $destination -Recurse
Copy-Item -LiteralPath "$official\core\obs-x264", "$official\core\obs-outputs", "$official\core\obs-ffmpeg" -Destination (Join-Path $destination 'core') -Recurse
Set-Content -LiteralPath (Join-Path $config 'user.ini') -Encoding ascii -Value "[General]`r`nFirstRun=true"
Set-Content -LiteralPath (Join-Path $config 'global.ini') -Encoding ascii -Value "[General]`r`nEnableAutoUpdates=false"

$launcher = Join-Path $destination 'Open-Portable-OBS-Lab.cmd'
Set-Content -LiteralPath $launcher -Encoding ascii -Value @'
@echo off
setlocal
set OBS_PLUGINS_PATH=
set OBS_LEGACY_PLUGINS_PATH=
set OBS_LEGACY_PLUGINS_DATA_PATH=
set QT_PLUGIN_PATH=
set QT_QPA_PLATFORM_PLUGIN_PATH=
set QML_IMPORT_PATH=
set QML2_IMPORT_PATH=
pushd "%~dp0bin\64bit" || exit /b 1
.\obs64.exe --portable --disable-updater --disable-missing-files-check
popd
'@
Write-Output $launcher
