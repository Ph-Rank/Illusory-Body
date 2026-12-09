param(
    [Parameter(Mandatory)][string] $Output,
    [string] $Dotnet = 'dotnet',
    [string] $PackageCache,
    [string] $BuildWorkspace
)

$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$project = Join-Path $repo 'src/VnUpscaler.WinUI'
$destination = [IO.Path]::GetFullPath($Output)
if ([IO.Path]::GetPathRoot($destination) -ine [IO.Path]::GetPathRoot($repo)) {
    throw 'The WinUI build output must stay on the checkout drive.'
}
if ((Test-Path -LiteralPath $destination) -and (Get-ChildItem -LiteralPath $destination -Force | Select-Object -First 1)) {
    throw 'Use a fresh output directory for the WinUI build.'
}
if (!$PackageCache) { $PackageCache = Join-Path $repo 'work/winui-nuget' }
$cache = [IO.Path]::GetFullPath($PackageCache)
if ([IO.Path]::GetPathRoot($cache) -ine [IO.Path]::GetPathRoot($repo)) {
    throw 'The WinUI dependency cache must stay on the checkout drive.'
}

$env:DOTNET_CLI_HOME = Join-Path $repo 'work/winui-dotnet-home'
$env:DOTNET_GENERATE_ASPNET_CERTIFICATE = 'false'
$env:DOTNET_CLI_TELEMETRY_OPTOUT = '1'
$properties = @('-p:Platform=x64', "-p:RestorePackagesPath=$cache")
$assetsFile = Join-Path $project 'obj/project.assets.json'
if ($BuildWorkspace) {
    $scratch = (Resolve-Path -LiteralPath $BuildWorkspace).ProviderPath
    if ([IO.Path]::GetDirectoryName($scratch) -ne (Join-Path $repo 'work') -or [IO.Path]::GetFileName($scratch) -notlike 'package-*') {
        throw 'The WinUI package workspace must be under work.'
    }
    $artifacts = Join-Path $scratch 'managed'
    $properties += @('--artifacts-path', $artifacts, '--disable-build-servers')
    $assetsFile = Join-Path $artifacts 'obj/VnUpscaler.WinUI/project.assets.json'
}
Push-Location -LiteralPath $project
try {
    & $Dotnet restore 'VnUpscaler.WinUI.csproj' --locked-mode @properties
    if ($LASTEXITCODE) { throw 'Locked WinUI dependency restore failed.' }
    & $Dotnet publish 'VnUpscaler.WinUI.csproj' --no-restore -c Release @properties `
        -p:DebugType=None -p:DebugSymbols=false -o $destination
    if ($LASTEXITCODE) { throw 'Self-contained WinUI publishing failed.' }

    $assets = Get-Content -LiteralPath $assetsFile -Raw | ConvertFrom-Json -AsHashtable
    $packages = @($assets.libraries.Keys)
    foreach ($framework in $assets.project.frameworks.Values) {
        foreach ($item in $framework.downloadDependencies) {
            $version = $item.version.Trim('[', ']').Split(',')[0].Trim()
            $packages += $item.name + '/' + $version
        }
    }
    foreach ($package in ($packages | Sort-Object -Unique)) {
        $path = Join-Path $cache $package.ToLowerInvariant()
        if (!(Test-Path -LiteralPath $path)) { continue }
        $notices = @(Get-ChildItem -LiteralPath $path -File | Where-Object Name -Match 'license|notice|copying')
        if (!$notices.Count) { continue }
        $target = Join-Path (Join-Path $destination 'licenses') $package
        New-Item -ItemType Directory -Path $target -Force | Out-Null
        foreach ($notice in $notices) { Copy-Item -LiteralPath $notice.FullName -Destination $target }
    }
} finally {
    Pop-Location
}
