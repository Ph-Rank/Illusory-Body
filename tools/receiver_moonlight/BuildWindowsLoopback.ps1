[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('^[a-zA-Z0-9][a-zA-Z0-9-]{0,37}$')]
    [string]$RunName,
    [switch]$MouseReplay,
    [switch]$DesktopPointer,
    [switch]$LatencyProbe,
    [switch]$HostFitPointer,
    [switch]$CodecProbe,
    [string]$ArtCnnShader,
    [switch]$ArtCnnSettings,
    [switch]$PortableReceiver
)

$ErrorActionPreference = 'Stop'
$workspace = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if ($workspace -ne 'E:\VN-Upscaler') {
    throw 'This lab builds only under E:\VN-Upscaler.'
}

$work = Join-Path $workspace 'work'
$variant = if ($PortableReceiver) { 'portable' } else { 'loopback' }
$source = Join-Path $work "moonlight-windows-$variant-source-$RunName"
$build = Join-Path $work "moonlight-windows-$variant-build-$RunName"
$stage = if ($PortableReceiver) {
    Join-Path $workspace "artifacts\moonlight-qt-vn-portable-$RunName"
} else {
    Join-Path $work "moonlight-win-loopback-profile-$RunName"
}
$baseline = Join-Path $work 'moonlight-aspect-source'
$runtime = Join-Path $workspace 'artifacts\moonlight-qt-vn-portable-x64'
$qt = Join-Path $work 'qt-6.11.1'
$jom = Join-Path $work 'moonlight-receiver-build\jom\jom.exe'
$vs = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
$topPatch = Join-Path $PSScriptRoot 'moonlight-990229f-windows-loopback-lab.patch'
$commonPatch = Join-Path $PSScriptRoot 'moonlight-common-c-ff76040-windows-loopback-lab.patch'
$mousePatch = Join-Path $PSScriptRoot 'moonlight-990229f-windows-loopback-mouse-lab.patch'
$desktopPointerPatch = Join-Path $PSScriptRoot 'moonlight-990229f-windows-desktop-pointer-lab.patch'
$rotationPatch = Join-Path $PSScriptRoot 'moonlight-990229f-windows-rotate-lab.patch'
$hostFitPointerPatch = Join-Path $PSScriptRoot 'moonlight-990229f-vn-host-fit-lab.patch'
$passivePointerPatch = Join-Path $PSScriptRoot 'moonlight-990229f-vn-passive-pointer-lab.patch'
$latencyPatch = Join-Path $PSScriptRoot 'moonlight-990229f-windows-loopback-latency.patch'
$codecPatch = Join-Path $PSScriptRoot 'moonlight-990229f-vn-codec-lab.patch'
$codecPassivePatch = Join-Path $PSScriptRoot 'moonlight-990229f-vn-passive-codec-lab.patch'
$artPatch = Join-Path $PSScriptRoot 'moonlight-990229f-vn-artcnn.patch'
$artSettings = Join-Path $PSScriptRoot 'moonlight-990229f-vn-artcnn-settings.patch'
$artHeader = Join-Path $PSScriptRoot 'VnArtCnnHook.h'
$baseHead = '990229fbb8bd31348adb773c1a3f0a624145cb1d'
$commonHead = 'ff760406382ab819c1d371e954ac6a3de4f9984a'
if ($PortableReceiver -and ($MouseReplay -or !$ArtCnnSettings)) {
    throw 'The updated portable receiver uses the ArtCNN settings and the ordinary Moonlight input path.'
}
if ($LatencyProbe -and ($MouseReplay -or $PortableReceiver -or $ArtCnnShader -or $ArtCnnSettings)) {
    throw 'The latency comparator uses the isolated receiver and the fixed Lanczos render path.'
}
if ($HostFitPointer -and !$MouseReplay) {
    throw 'The encoder-fit pointer probe uses the existing scoped mouse replay path.'
}
if ($DesktopPointer -and (!$MouseReplay -or $PortableReceiver -or $HostFitPointer)) {
    throw 'The Windows pointer experiment uses the 1280 by 720 loopback mouse fixture.'
}
if ($CodecProbe -and ($MouseReplay -or $PortableReceiver -or $LatencyProbe -or $ArtCnnSettings -or $ArtCnnShader)) {
    throw 'The native codec probe uses the fixed isolated receiver and its Lanczos render path.'
}

function Invoke-GitIn([string]$Directory, [string[]]$GitArguments) {
    $safe = $Directory.Replace('\', '/')
    $output = & git -c "safe.directory=$safe" -C $Directory @GitArguments
    if ($LASTEXITCODE -ne 0) {
        throw "Git failed in $Directory."
    }
    return $output
}

foreach ($candidate in @($source, $build, $stage)) {
    if (Test-Path -LiteralPath $candidate) {
        throw "Existing destination $candidate."
    }
}
foreach ($inputPath in @($baseline, $runtime, $qt, $jom, $vs, $topPatch, $commonPatch)) {
    if (-not (Test-Path -LiteralPath $inputPath)) {
        throw "Missing pinned build input $inputPath."
    }
}
if ($MouseReplay -and -not (Test-Path -LiteralPath $mousePatch)) {
    throw 'The fixed lab mouse replay patch is missing.'
}
if ($LatencyProbe -and -not (Test-Path -LiteralPath $latencyPatch)) {
    throw 'The Vulkan latency comparator patch is missing.'
}
$artInputs = @()
if ($ArtCnnSettings -and !$ArtCnnShader) {
    throw 'The receiver scaler setting requires the pinned ArtCNN shader.'
}
if ($ArtCnnShader) {
    $shader = (Resolve-Path -LiteralPath $ArtCnnShader).Path
    if ([System.IO.Path]::GetPathRoot($shader) -ine 'E:\' -or
        (Get-FileHash -LiteralPath $shader -Algorithm SHA256).Hash -ne
            '03D0B3D31CB82C898A94A46663021A3E8F02C5A21D69C5CFDF0208DE4BFD453E') {
        throw 'ArtCNN must use the exact pinned original C4F16 on E.'
    }
    $artInputs = @($shader, $artHeader)
}

$baseCommon = Join-Path $baseline 'moonlight-common-c\moonlight-common-c'
if ((Invoke-GitIn $baseline @('rev-parse', 'HEAD')) -ne $baseHead -or
    (Invoke-GitIn $baseCommon @('rev-parse', 'HEAD')) -ne $commonHead) {
    throw 'Unexpected upstream source revisions.'
}

$baseRuntimeExe = Join-Path $runtime 'Moonlight.exe'
$baseRuntimeHash = (Get-FileHash -LiteralPath $baseRuntimeExe -Algorithm SHA256).Hash
if ($baseRuntimeHash -ne 'D547EC73EE3A0FFBB7CD414CBDAE08C30693B44E45C289F41EBC332D22C13564') {
    throw 'Unexpected base portable Moonlight runtime.'
}

& robocopy $baseline $source /E /XD .git /XF .git /NFL /NDL /NJH /NJS /NP | Out-Null
if ($LASTEXITCODE -gt 7) {
    throw 'Copying the E-drive source failed.'
}

Invoke-GitIn $source @('init', '-q')
$patches = @()
if (!$PortableReceiver) {
    $common = Join-Path $source 'moonlight-common-c\moonlight-common-c'
    Invoke-GitIn $common @('init', '-q')
    Invoke-GitIn $source @('apply', '--check', $topPatch)
    Invoke-GitIn $common @('apply', '--check', $commonPatch)
    Invoke-GitIn $source @('apply', $topPatch)
    Invoke-GitIn $common @('apply', $commonPatch)
    $patches = @($topPatch, $commonPatch)
}
if ($CodecProbe) {
    foreach ($experimentPatch in @($codecPatch, $codecPassivePatch)) {
        Invoke-GitIn $source @('apply', '--check', $experimentPatch)
        Invoke-GitIn $source @('apply', $experimentPatch)
        $patches += $experimentPatch
    }
}
if ($MouseReplay) {
    Invoke-GitIn $source @('apply', '--check', $mousePatch)
    Invoke-GitIn $source @('apply', $mousePatch)
    $patches += $mousePatch
}
if ($DesktopPointer) {
    foreach ($pointerPatch in @($desktopPointerPatch, $rotationPatch)) {
        Invoke-GitIn $source @('apply', '--check', $pointerPatch)
        Invoke-GitIn $source @('apply', $pointerPatch)
        $patches += $pointerPatch
    }
}
if ($HostFitPointer) {
    foreach ($pointerPatch in @($hostFitPointerPatch, $passivePointerPatch)) {
        Invoke-GitIn $source @('apply', '--check', $pointerPatch)
        Invoke-GitIn $source @('apply', $pointerPatch)
        $patches += $pointerPatch
    }
}
if ($LatencyProbe) {
    Invoke-GitIn $source @('apply', '--check', $latencyPatch)
    Invoke-GitIn $source @('apply', $latencyPatch)
    $patches += $latencyPatch
}
if ($ArtCnnShader) {
    Invoke-GitIn $source @('apply', '--check', $artPatch)
    Invoke-GitIn $source @('apply', $artPatch)
    Copy-Item -LiteralPath $shader -Destination (Join-Path $source 'app\res\ArtCNN_C4F16.glsl')
    Copy-Item -LiteralPath $artHeader -Destination (Join-Path $source 'app\streaming\video\ffmpeg-renderers\vnartcnn.h')
    $patches += $artPatch
}
if ($ArtCnnSettings) {
    Invoke-GitIn $source @('apply', '--check', $artSettings)
    Invoke-GitIn $source @('apply', $artSettings)
    & (Join-Path $qt 'bin\lrelease.exe') (Join-Path $source 'app\languages\qml_zh_CN.ts') `
        -qm (Join-Path $source 'app\languages\qml_zh_CN.qm')
    if ($LASTEXITCODE -ne 0) { throw 'Could not compile the receiver control translation.' }
    $patches += $artSettings
}

$temp = Join-Path $build 'temp'
New-Item -ItemType Directory -Path $temp | Out-Null
$cmd = Join-Path $build 'build-local.cmd'
$gitDirectory = Split-Path -Parent (Get-Command git.exe -CommandType Application | Select-Object -First 1 -ExpandProperty Source)
$cmdText = @"
@echo off
setlocal
set "TEMP=$temp"
set "TMP=$temp"
set "PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem;%SystemRoot%\System32\WindowsPowerShell\v1.0;$gitDirectory"
call "$vs"
if errorlevel 1 exit /b 1
set "PATH=$qt\bin;%PATH%"
"$qt\bin\qmake.exe" "$source\moonlight-qt.pro" >configure.log 2>&1
if errorlevel 1 exit /b 1
"$jom" -j 2 release >build.log 2>&1
exit /b %ERRORLEVEL%
"@
Set-Content -LiteralPath $cmd -Value $cmdText -Encoding ascii
Push-Location $build
try {
    & cmd /d /c $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "Building the lab failed. See $build\configure.log and build.log."
    }
}
finally {
    Pop-Location
}

if ($PortableReceiver) {
    $excluded = @('Moonlight.exe', 'SHA256SUMS.txt', 'README.md')
} else {
    $excluded = @('Moonlight.exe', 'Start-VN-Moonlight.cmd', 'SHA256SUMS.txt', 'README.md', 'TWO-ENDPOINT-VALIDATION.md')
}
& robocopy $runtime $stage /E /XF @excluded /NFL /NDL /NJH /NJS /NP | Out-Null
if ($LASTEXITCODE -gt 7) {
    throw 'Copying the verified runtime failed.'
}
$exeName = if ($PortableReceiver) { 'Moonlight.exe' } else { 'Moonlight-VN-Loopback.exe' }
$executable = Join-Path $stage $exeName
Copy-Item -LiteralPath (Join-Path $build 'app\release\Moonlight.exe') -Destination $executable
$offscreenPlugin = $null
$provenance = Join-Path $stage 'provenance'
if ($PortableReceiver) {
    Copy-Item -LiteralPath $patches -Destination (Join-Path $provenance 'patches')
    $artSource = Split-Path -Parent (Split-Path -Parent $shader)
    Copy-Item -LiteralPath (Join-Path $artSource 'LICENSE') -Destination (Join-Path $stage 'licenses\ArtCNN-MIT.txt')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'PORTABLE-ARTCNN.md') -Destination (Join-Path $stage 'README.md')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'BuildWindowsLoopback.ps1') -Destination $provenance
} else {
    $offscreenPlugin = Join-Path $stage 'platforms\qoffscreen.dll'
    Copy-Item -LiteralPath (Join-Path $qt 'plugins\platforms\qoffscreen.dll') -Destination $offscreenPlugin
    New-Item -ItemType File -Path (Join-Path $stage 'vn-loopback-profile.dat') | Out-Null
    Copy-Item -LiteralPath $patches -Destination $provenance
}
if ($artInputs.Count) {
    New-Item -ItemType Directory -Path (Join-Path $stage 'provenance\ArtCNN') | Out-Null
    Copy-Item -LiteralPath $artInputs -Destination (Join-Path $stage 'provenance\ArtCNN')
}
$artReceipts = @()
if ($artInputs.Count) {
    $artReceipts = @(Get-FileHash -LiteralPath $artInputs -Algorithm SHA256 | ForEach-Object {
        [ordered]@{ name = Split-Path -Leaf $_.Path; sha256 = $_.Hash.ToLowerInvariant() }
    })
}

$receipt = [ordered]@{
    variant = $variant
    labTransportGuards = !$PortableReceiver
    moonlightUpstream = $baseHead
    moonlightCommonUpstream = $commonHead
    qt = '6.11.1'
    mouseReplay = $MouseReplay.IsPresent
    desktopPointer = $DesktopPointer.IsPresent
    hostFitPointer = $HostFitPointer.IsPresent
    latencyProbe = $LatencyProbe.IsPresent
    codecProbe = $CodecProbe.IsPresent
    artCnn = $artReceipts
    artCnnSettings = $ArtCnnSettings.IsPresent
    executableSHA256 = (Get-FileHash -LiteralPath $executable -Algorithm SHA256).Hash.ToLowerInvariant()
    offscreenPluginSHA256 = if ($offscreenPlugin) { (Get-FileHash -LiteralPath $offscreenPlugin -Algorithm SHA256).Hash.ToLowerInvariant() } else { $null }
    baselineReceiverSHA256 = $baseRuntimeHash.ToLowerInvariant()
    patches = @(Get-FileHash -LiteralPath $patches -Algorithm SHA256 | ForEach-Object {
        [ordered]@{ name = Split-Path -Leaf $_.Path; sha256 = $_.Hash.ToLowerInvariant() }
    })
}
$receipt | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $provenance "windows-$variant-build.json") -Encoding utf8
$receipt
