# SPDX-License-Identifier: GPL-3.0-only
# Run from an x64 Developer PowerShell with Rust and the restored native packages.
[CmdletBinding()]
param([switch] $Graphics, [switch] $InputCoreOnly)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Invoke-CoreCheck {
    param([string] $Tool, [string[]] $Arguments)
    & $Tool @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Tool $($Arguments -join ' ') exited with code $LASTEXITCODE"
    }
}

function Test-NativeWorker {
    param([string] $Name, [string[]] $Libraries, [switch] $Gpu)
    $compiler = @('/nologo','/std:c++20','/O2','/utf-8','/EHsc','/W4','/WX','/permissive-')
    if (!$Gpu) {
        $compiler += @('/DWIN32_LEAN_AND_MEAN','/DNOMINMAX','/DUNICODE','/D_UNICODE',
            '/Isrc/Magpie.Core', "/I$wil")
    }
    $exe = Join-Path $out "$Name.exe"
    $compiler += @("/Fo$out\$Name.obj", "/Fe$exe", "tools/shader_tests/$Name.cpp", '/link')
    Invoke-CoreCheck 'cl.exe' ($compiler + $Libraries)
    if ($Gpu) {
        Invoke-CoreCheck $exe @('--plans')
        Invoke-CoreCheck $exe @('--warp','--plans')
    } else {
        Invoke-CoreCheck $exe @()
    }
}

Push-Location -LiteralPath (Resolve-Path -LiteralPath "$PSScriptRoot/../..")
try {
    $out = (New-Item -Path 'work/core-tests' -ItemType Directory -Force).FullName
    [xml]$packages = Get-Content -LiteralPath 'src/Magpie.Core/packages.config' -Raw
    $package = $packages.packages.package | Where-Object id -eq 'Microsoft.Windows.ImplementationLibrary'
    $wil = (Resolve-Path -LiteralPath "packages/$($package.id).$($package.version)/include").Path
    $manifest = @('--manifest-path','src/ib-core/Cargo.toml')
    Invoke-CoreCheck 'cargo.exe' (@('fmt') + $manifest + @('--check'))
    Invoke-CoreCheck 'cargo.exe' (@('test') + $manifest + @('--offline','--locked','--release'))
    Invoke-CoreCheck 'cargo.exe' (@('clippy') + $manifest + @('--offline','--locked','--all-targets','--','-D','warnings'))

    # A rebuild of the test project prevents stale header-only dependencies
    # when the Visual C++ file tracker is disabled. Keep all its outputs here.
    Invoke-CoreCheck 'MSBuild.exe' @('tools/InputTests/InputTests.vcxproj','-m:1','-nr:false','-t:Rebuild',
        '-verbosity:minimal','-p:Configuration=Release;Platform=x64;TrackFileAccess=false',
        '-p:OutDir=..\..\work\core-tests\bin\','-p:IntDir=..\..\work\core-tests\obj\')
    # Full input coverage needs a quiet desktop. Keep those tests enabled
    # by default and explicitly identify the reduced, pure input run.
    $inputArguments = @()
    if ($InputCoreOnly) {
        Write-Host 'Input core only. Desktop input cases are excluded from this run.'
        $inputArguments = @('--input-core')
    }
    Invoke-CoreCheck (Join-Path $out 'bin/InputTests.exe') $inputArguments
    Test-NativeWorker 'RenderThreadTests' @('User32.lib')
    Test-NativeWorker 'CompositionQueueTests' @('User32.lib','Ole32.lib')
    Test-NativeWorker 'CaptureRetirementTests' @('User32.lib','WindowsApp.lib','RuntimeObject.lib','OleAut32.lib')
    Test-NativeWorker 'DispatcherTests' @('User32.lib','WindowsApp.lib','RuntimeObject.lib','CoreMessaging.lib')
    if ($Graphics) {
        Test-NativeWorker 'GpuFrameTests' @('D3D11.lib','DXGI.lib','D3DCompiler.lib','Ole32.lib') -Gpu
    }
} finally {
    Pop-Location
}
