[CmdletBinding()]
param(
    [ValidateSet('x64', 'x86')]
    [string]$Architecture = 'x64'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$work = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\work\onscripter-sdk'))
if ([IO.Path]::GetPathRoot($work) -ine 'E:\') { throw 'The fixture workspace must be on E.' }
$bundleName = if ($Architecture -eq 'x64') { 'ogapee-clean-20230825' } else {
    'ogapee-x86-20230825-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
}
$bundle = Join-Path $work $bundleName
$engine = Join-Path $bundle 'onscripter-20230825'
$temp = Join-Path $work 'build-temp'
$props = Join-Path $work 'unused-props'
New-Item -ItemType Directory -Path $work, $temp, $props -Force | Out-Null

function Get-PinnedSource([string]$Url, [string]$Checkout, [string]$ExpectedHead) {
    if (-not (Test-Path -LiteralPath $Checkout)) {
        git clone --depth 1 --branch 20230825 $Url $Checkout
        if ($LASTEXITCODE) { throw "Cannot retrieve pinned source from $Url." }
    }
    $safe = 'safe.directory=' + $Checkout.Replace('\', '/')
    $head = git -c $safe -C $Checkout rev-parse HEAD
    if ($LASTEXITCODE -or $head -cne $ExpectedHead) { throw "Unexpected source revision in $Checkout." }
    $edits = git -c $safe -C $Checkout status --porcelain --untracked-files=no
    if ($LASTEXITCODE -or $edits) { throw "The pinned source contains tracked edits in $Checkout." }
}

Get-PinnedSource 'https://github.com/ogapee/onscripter_win.git' $bundle '871735c11da8aa2a3244b74a6c1926a926d5170f'
Get-PinnedSource 'https://github.com/ogapee/onscripter.git' $engine '706b932a03277901fe11e10d41b2f31f2eac09b1'

$msbuild = Get-Command MSBuild.exe -ErrorAction SilentlyContinue
if ($msbuild) {
    $msbuildPath = $msbuild.Source
} else {
    $locator = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
    $msbuildPath = & $locator -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\Current\Bin\MSBuild.exe' |
        Select-Object -First 1
    if (-not $msbuildPath) { throw 'MSBuild with v145 and Windows SDK 10.0.26100 is required.' }
}

$properties = @('/p:Configuration=Release', "/p:Platform=$Architecture", '/p:PlatformToolset=v145',
    '/p:WindowsTargetPlatformVersion=10.0.26100.0', '/p:ImportDirectoryBuildProps=false',
    '/p:ImportDirectoryBuildTargets=false', '/p:TrackFileAccess=false', ('/p:UserRootDir=' + $props + '\'))
$oldTemp, $oldTmp, $oldOptions = $env:TEMP, $env:TMP, $env:_CL_
try {
    $env:TEMP = $temp
    $env:TMP = $temp
    if ($Architecture -eq 'x86') {
        python -B (Join-Path $PSScriptRoot 'onscripter\retarget-win32.py') $bundle
        if ($LASTEXITCODE) { throw 'Preparing the ONScripter Win32 build failed.' }
    }
    $env:_CL_ = '/D_CRT_SECURE_NO_WARNINGS /D_CRT_NONSTDC_NO_WARNINGS'
    $dependenciesLog = Join-Path $bundle 'dependencies-build.log'
    & $msbuildPath (Join-Path $bundle 'ONScripter_win.sln') /nologo /m:2 /nr:false /v:quiet @properties *> $dependenciesLog
    if ($LASTEXITCODE) { throw "ONScripter dependencies failed. See $dependenciesLog." }

    $env:_CL_ += ' /source-charset:.932 /execution-charset:.932'
    $engineLog = Join-Path $bundle 'engine-build.log'
    & $msbuildPath (Join-Path $engine 'ONScripter.sln') /nologo /m:2 /nr:false /v:quiet @properties *> $engineLog
    if ($LASTEXITCODE) { throw "ONScripter failed. See $engineLog." }
} finally {
    $env:TEMP, $env:TMP, $env:_CL_ = $oldTemp, $oldTmp, $oldOptions
}

$binary = if ($Architecture -eq 'x64') { 'x64\Release\ONScripter.exe' } else { 'Release\ONScripter.exe' }
Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $engine $binary)
