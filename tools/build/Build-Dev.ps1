[CmdletBinding()]
param(
    [string] $MSBuild = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe',
    [switch] $SkipDependencyRestore,
    [switch] $BuildEffectLab,
    [switch] $DisableCompilerTracking,
    [switch] $FreshNativeBuild,
    [string] $PackageWorkspace,
    [ValidatePattern('^[A-Za-z0-9-]+$')]
    [string] $ArtifactName = 'native-x64'
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).Path
$work = Join-Path $repo 'work'
$build = Join-Path $work 'native-build-x64'
$out = Join-Path $repo "artifacts\$ArtifactName"
if ($PackageWorkspace) {
    $scratch = (Resolve-Path -LiteralPath $PackageWorkspace).ProviderPath
    if ([IO.Path]::GetDirectoryName($scratch) -ne $work -or [IO.Path]::GetFileName($scratch) -notlike 'package-*') {
        throw 'The package build workspace must be a new directory under work.'
    }
    $build = Join-Path $scratch 'native'
    $out = Join-Path $scratch 'payload'
    if ((Test-Path -LiteralPath $build) -or (Test-Path -LiteralPath $out)) {
        throw 'The package build workspace already has native output.'
    }
    $FreshNativeBuild = $true
} elseif ($FreshNativeBuild) {
    $build = Join-Path $work "native-build-$ArtifactName"
    if (Test-Path -LiteralPath $build) {
        throw "A fresh build directory already exists at $build. Pick another ArtifactName to retain the previous build."
    }
}
$venvScripts = Join-Path $work 'build-venv\Scripts'
if (!(Test-Path -LiteralPath (Join-Path $venvScripts 'conan.exe'))) {
    throw "Expected Conan in $venvScripts. See docs/VN-Upscaler.md."
}

$env:Path = "$venvScripts;$env:Path"
$env:CONAN_HOME = Join-Path $work 'conan'
$env:NUGET_PACKAGES = Join-Path $work 'nuget-global'
$env:NUGET_HTTP_CACHE_PATH = Join-Path $work 'nuget-http'
$env:TEMP = Join-Path $work 'temp'
$env:TMP = $env:TEMP
New-Item -ItemType Directory -Path $env:TEMP, $out, $build -Force | Out-Null

$timestamp = (Get-Date -Format yyyyMMdd-HHmmss) + "-$PID"
$properties = "SolutionDir=$repo\;Configuration=Release;Platform=x64;DisablePDB=true;OutBaseDir=$build\;TrackFileAccess=false"
$driveFormat = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($repo)).DriveFormat
if ($DisableCompilerTracking -or $driveFormat -eq 'exFAT' -or $FreshNativeBuild) {
    # The exFAT development drive can also stall nested MSVC workers without tracking.
    $properties += ';VnSerialBuild=true'
}
$nativeProperties = $properties
if ($FreshNativeBuild) {
    $nativeProperties += ";VnBuildRoot=$build"
}
function Invoke-Build([string] $Project, [string] $Target, [string] $Label, [string] $Properties) {
    $log = Join-Path $work "native-$Label-$timestamp.log"
    $workers = if ($Properties -like '*VnSerialBuild=true*') { '-m:1' } else { '-m:4' }
    & $MSBuild $Project $workers '-nr:false' "-t:$Target" "-p:$Properties" "-flp:logfile=$log;verbosity=normal" '-verbosity:minimal'
    if ($LASTEXITCODE -ne 0) {
        throw "Build step $Label failed ($LASTEXITCODE). See $log"
    }
}

Push-Location $repo
try {
    if (!$SkipDependencyRestore) {
        Invoke-Build 'Magpie.slnx' 'Restore' 'nuget' 'RestorePackagesConfig=true;Configuration=Release;Platform=x64'
        Invoke-Build 'src\_ConanDeps\_ConanDeps.vcxproj' 'Build' 'dependencies' "$properties;SolutionPath=$repo\Magpie.slnx"
    }
    Invoke-Build 'src\VnUpscaler\VnUpscaler.vcxproj' 'Build' 'host' $nativeProperties
    Invoke-Build 'src\VnUpscaler.Player\VnVolumeInventory.vcxproj' 'Build' 'volume-inventory' $nativeProperties
    if ($BuildEffectLab) {
        # The host just built Magpie.Core for this configuration and output root.
        Invoke-Build 'tools\shader_tests\EffectLab.vcxproj' 'Build' 'effect-lab' "$nativeProperties;BuildProjectReferences=false"
    }

    $effects = @(
        'StubDefs.hlsli',
        'Bicubic.hlsl',
        'Bilinear.hlsl',
        'Lanczos.hlsl',
        'CuNNy2\CuNNy-4x16-NVL.hlsl',
        'CuNNy2\CuNNy-fast-NVL.hlsl',
        'FSRCNNX\FSRCNNX_LineArt.hlsl',
        'Anime4K\Anime4K_Upscale_S.hlsl',
        'Anime4K\Anime4K_Upscale_Denoise_L.hlsl',
        'Anime4K\Anime4K_Upscale_Denoise_VL.hlsl',
        'Anime4K\Anime4K_Upscale_Denoise_UL.hlsl',
        'Anime4K\LICENSE.upstream.txt',
        'RAVU\RAVU_Lite_AR_R3.hlsl',
        'RAVU\prescalers.hlsli',
        'RAVU\ravu_lite_lut3_f16.dds',
        'VisualNovel\CuNNy-4x16-NVL-Dialogue.hlsl',
        'VisualNovel\PixelCoverage.hlsl',
        'VisualNovel\VnOutputFit.hlsl',
        'VisualNovel\ArtCNN_C4F16.hlsl'
    )
    foreach ($relative in $effects) {
        $target = Join-Path $out "effects\$relative"
        New-Item -ItemType Directory -Path (Split-Path -Parent $target) -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $repo "src\Effects\$relative") -Destination $target -Force
    }
    if ($PackageWorkspace) {
        Invoke-Build 'src\VnUpscaler.Player\VnBakeEffects.vcxproj' 'Build' 'bundled-effect-cache' "$nativeProperties;BuildProjectReferences=false"
        & (Join-Path $build 'VnBakeEffects.exe') $out
        if ($LASTEXITCODE -ne 0) { throw "Bundling the default game effects failed ($LASTEXITCODE)." }
    }
    Copy-Item -LiteralPath (Join-Path $repo 'LICENSE') -Destination $out -Force
    Copy-Item -LiteralPath (Join-Path $repo 'docs\VN-Upscaler.md') -Destination $out -Force
    Copy-Item -LiteralPath (Join-Path $build 'VnUpscaler.exe') -Destination $out -Force
    Copy-Item -LiteralPath (Join-Path $build 'VnVolumeInventory.exe') -Destination $out -Force
    Get-FileHash -LiteralPath (Join-Path $out 'VnUpscaler.exe') -Algorithm SHA256
} finally {
    Pop-Location
}
