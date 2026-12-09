[CmdletBinding()]
param(
    [ValidateSet('x64', 'Win32', 'Both')]
    [string]$Platform = 'x64',
    [switch]$Smoke
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$locator = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
$msbuild = Get-Command MSBuild.exe -ErrorAction SilentlyContinue
if ($msbuild) {
    $msbuildPath = $msbuild.Source
} elseif (Test-Path -LiteralPath $locator) {
    $msbuildPath = & $locator -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\Current\Bin\MSBuild.exe' |
        Select-Object -First 1
}
if (-not (Test-Path variable:msbuildPath) -or -not $msbuildPath) {
    throw 'MSBuild was not found. Visual Studio Build Tools with C++ and a Windows SDK is required.'
}

$fixtureProject = Join-Path $PSScriptRoot 'VnEngineFixture.vcxproj'
$workRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\work\fixtures'))
$platforms = if ($Platform -eq 'Both') { @('x64', 'Win32') } else { @($Platform) }
foreach ($fixturePlatform in $platforms) {
    & $msbuildPath $fixtureProject /nologo /m /v:minimal /p:Configuration=Release "/p:Platform=$fixturePlatform"
    if ($LASTEXITCODE -ne 0) { throw "Build failed for $fixturePlatform." }
}
if (-not $Smoke) { return }

$logRootName = 'smoke-{0}-{1}' -f [DateTime]::UtcNow.ToString('yyyyMMdd-HHmmss'), [guid]::NewGuid().ToString('N').Substring(0, 6)
$logRoot = New-Item -ItemType Directory -Path (Join-Path $workRoot $logRootName)
foreach ($fixturePlatform in $platforms) {
    $binPath = if ($fixturePlatform -eq 'Win32') { 'bin\Win32\VnEngineFixture.exe' } else { 'bin\VnEngineFixture.exe' }
    $fixtureExe = Join-Path $workRoot $binPath
    $renderers = @('gdi', 'd3d11', 'd3d9')
    if ($fixturePlatform -eq 'Win32') { $renderers += 'ddraw' }
    foreach ($backend in $renderers) {
        $fixtureArgs = @('--renderer', $backend, '--duration', '2', '--self-test')
        $expectedWidth = if ($backend -eq 'd3d11') { 1280 } else { 800 }
        $expectedHeight = if ($backend -eq 'd3d11') { 720 } else { 600 }
        $tracePath = Join-Path $logRoot.FullName "$fixturePlatform-$backend.jsonl"
        $fixtureArgs += @('--width', "$expectedWidth", '--height', "$expectedHeight", '--log', ('"{0}"' -f $tracePath))
        if ($backend -eq 'gdi') { $fixtureArgs += '--legacy-dpi' }
        if ($backend -eq 'd3d11') { $fixtureArgs += '--nvl' }
        $fixture = Start-Process -FilePath $fixtureExe -ArgumentList $fixtureArgs -PassThru
        if (-not $fixture.WaitForExit(15000)) {
            $fixture.CloseMainWindow() | Out-Null
            throw "Fixture $fixturePlatform $backend failed to exit at its time limit. Log: $tracePath"
        }
        if (-not (Test-Path -LiteralPath $tracePath)) {
            throw "Fixture $fixturePlatform $backend failed before it could log. Exit $($fixture.ExitCode)."
        }
        $trace = @(Get-Content -LiteralPath $tracePath | ForEach-Object { ConvertFrom-Json $_ })
        $geometry = $trace | Where-Object event -eq 'ready' | Select-Object -First 1
        $render = $trace | Where-Object event -eq 'render-ready' | Select-Object -First 1
        $errors = @($trace | Where-Object event -eq 'render-error')
        if ($fixture.ExitCode -ne 0 -or -not $geometry -or -not $render -or $errors.Count -ne 0) {
            throw "Fixture $fixturePlatform $backend did not render successfully. Exit $($fixture.ExitCode). Log: $tracePath"
        }
        if ($geometry.width -ne $expectedWidth -or $geometry.height -ne $expectedHeight) {
            throw "Unexpected $backend client dimensions $($geometry.width)x$($geometry.height). Log: $tracePath"
        }
        if ($backend -eq 'gdi' -and (-not $geometry.legacy_dpi -or $geometry.dpi -ne 96)) {
            throw "Legacy DPI fixture did not report DPI 96. Log: $tracePath"
        }
        $synthetic = @($trace | Where-Object synthetic)
        $expectedEvents = @('left-down', 'left-up', 'right-down', 'right-up', 'wheel', 'key-down', 'key-up', 'self-test-completed')
        foreach ($expectedEvent in $expectedEvents) {
            if ($expectedEvent -notin $synthetic.event) {
                throw "Missing $expectedEvent in fixture log $tracePath."
            }
        }
        foreach ($event in ($synthetic | Where-Object event -in @('left-down', 'left-up', 'right-down', 'right-up', 'wheel'))) {
            if (-not $event.inside -or $event.target -ne 5 -or
                $event.x -ne [int]($geometry.width / 2) -or $event.y -ne [int]($geometry.height / 2)) {
                throw "Fixture $backend missed its internal center target. Log: $tracePath"
            }
        }
        [pscustomobject]@{
            platform = $fixturePlatform
            renderer = $backend
            input = 'fixture-local synthetic messages'
            status = 'PASS'
            width = $geometry.width
            height = $geometry.height
            dpi = $geometry.dpi
            warp = $render.warp
            log = $tracePath
        }
    }
}
