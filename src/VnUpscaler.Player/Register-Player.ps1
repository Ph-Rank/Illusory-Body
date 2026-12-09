[CmdletBinding()]
param([switch] $CreateShortcut)

$ErrorActionPreference = 'Stop'

function Assert-RuntimeFile {
    param([string] $Path, [string] $ExpectedHash)

    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
        (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $ExpectedHash) {
        throw "Installed file differs: $Path"
    }
}

function Install-RuntimeFile {
    param([string] $SourceFile, [string] $DestinationFile, [string] $ExpectedHash)

    if (Test-Path -LiteralPath $DestinationFile) {
        Assert-RuntimeFile $DestinationFile $ExpectedHash
        return
    }
    $directory = [IO.Path]::GetDirectoryName($DestinationFile)
    $stagedFile = Join-Path $directory ('.vn-install-' + [Guid]::NewGuid().ToString('N') + '.tmp')
    $owned = $false
    try {
        $reader = [IO.File]::Open($SourceFile, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
        try {
            $writer = [IO.File]::Open($stagedFile, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
            $owned = $true
            try {
                $reader.CopyTo($writer)
                $writer.Flush($true)
            } finally {
                $writer.Dispose()
            }
        } finally {
            $reader.Dispose()
        }
        Assert-RuntimeFile $stagedFile $ExpectedHash
        try {
            [IO.File]::Move($stagedFile, $DestinationFile)
            $owned = $false
        } catch [IO.IOException] {
            if (!(Test-Path -LiteralPath $DestinationFile)) { throw }
            # Another install may have finished the same file.
            Assert-RuntimeFile $DestinationFile $ExpectedHash
        }
    } finally {
        if ($owned) { Remove-Item -LiteralPath $stagedFile -ErrorAction SilentlyContinue }
    }
}

function Write-VolumeReceipt {
    param([string] $Directory, [string[]] $Lines)

    $destination = Join-Path $Directory 'NTFS-VOLUMES.txt'
    $stagedFile = Join-Path $Directory ('.vn-volumes-' + [Guid]::NewGuid().ToString('N') + '.tmp')
    $bytes = [Text.Encoding]::ASCII.GetBytes([string]::Join([string][char]10, $Lines) + [char]10)
    $owned = $false
    try {
        $writer = [IO.File]::Open($stagedFile, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
        $owned = $true
        try {
            $writer.Write($bytes, 0, $bytes.Length)
            $writer.Flush($true)
        } finally { $writer.Dispose() }
        if (Test-Path -LiteralPath $destination) {
            $item = Get-Item -LiteralPath $destination -Force
            if ($item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
                throw 'Unexpected file isolation receipt.'
            }
            [IO.File]::Replace($stagedFile, $destination, [NullString]::Value)
        } else {
            [IO.File]::Move($stagedFile, $destination)
        }
        $owned = $false
    } finally {
        if ($owned) { Remove-Item -LiteralPath $stagedFile -ErrorAction SilentlyContinue }
    }
}

function Get-RegisteredRuntime {
    param($Package)

    if (!$Package) { return }
    if ($Package.IsDevelopmentMode) {
        if ($Package.InstallLocation) { return $Package.InstallLocation.TrimEnd('\') }
        return
    }
    if (!('VNUpscaler.DeploymentPackagePath' -as [type])) {
        Add-Type -TypeDefinition @"
using System.Runtime.InteropServices;
using System.Text;

namespace VNUpscaler {
    public static class DeploymentPackagePath {
        [DllImport("kernelbase.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
        public static extern int GetPackagePathByFullName2(string package, int type, ref uint count, StringBuilder path);
    }
}
"@
    }
    [uint32]$characters = 0
    # PackagePathType_EffectiveExternal selects the registered external location.
    $status = [VNUpscaler.DeploymentPackagePath]::GetPackagePathByFullName2($Package.PackageFullName, 5, [ref]$characters, $null)
    if ($status -ne 122 -or !$characters -or $characters -gt 32768) { return }
    $buffer = [Text.StringBuilder]::new([int]$characters)
    if ([VNUpscaler.DeploymentPackagePath]::GetPackagePathByFullName2($Package.PackageFullName, 5, [ref]$characters, $buffer) -eq 0) {
        return $buffer.ToString().TrimEnd('\')
    }
}

function Assert-IdentityPackage {
    param([string] $Path, [xml] $ApplicationManifest, [string] $RuntimeManifestHash)

    # Verify the signed build binding before invoking any extracted runtime tools.
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -cne $ApplicationManifest.Package.Identity.Publisher) {
        throw 'The MSIX identity package requires a trusted signature from its manifest publisher.'
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $package = [IO.Compression.ZipFile]::OpenRead($Path)
    try {
        $receipt = $package.GetEntry('BUILD-MANIFEST.sha256')
        $descriptor = $package.GetEntry('AppxManifest.xml')
        if (!$receipt -or $receipt.Length -gt 128 -or !$descriptor -or $descriptor.Length -gt 32768) {
            throw 'The MSIX identity package is missing its runtime binding.'
        }
        $reader = [IO.StreamReader]::new($receipt.Open())
        try { $boundHash = $reader.ReadToEnd().Trim() } finally { $reader.Dispose() }
        if ($boundHash -ne $RuntimeManifestHash) { throw 'The MSIX identity package was signed for a different runtime.' }
        $reader = [IO.StreamReader]::new($descriptor.Open())
        try { $identity = [xml]$reader.ReadToEnd() } finally { $reader.Dispose() }

        $externalNamespace = 'http://schemas.microsoft.com/appx/manifest/uap/windows10/10'
        $properties = $identity.Package.Properties
        $external = @($properties.ChildNodes | Where-Object { $_.LocalName -ceq 'AllowExternalContent' })
        if ($external.Count -ne 1 -or $external[0].NamespaceURI -cne $externalNamespace -or $external[0].InnerText -cne 'true') {
            throw 'The signed MSIX must use an external application location.'
        }
        $null = $properties.RemoveChild($external[0])
        $root = $identity.DocumentElement
        $root.RemoveAttribute('xmlns:uap10')
        $root.SetAttribute('IgnorableNamespaces', (($root.GetAttribute('IgnorableNamespaces') -split '\s+' |
            Where-Object { $_ -cne 'uap10' }) -join ' '))
        if ($root.OuterXml -cne $ApplicationManifest.DocumentElement.OuterXml) {
            throw 'The signed MSIX changed the application identity or isolation manifest.'
        }
    } finally { $package.Dispose() }
}

function Install-SignedIdentity {
    param([string] $Identity, [string] $Runtime, $Current)

    try {
        Add-AppxPackage -Path $Identity -ExternalLocation $Runtime -ErrorAction Stop
        return
    } catch {
        $packageConflict = $_.Exception.HResult -eq [int]0x80073CFB -or
            $_.Exception.Message -match '\b0x80073cfb\b'
        if (!$packageConflict -or !$Current -or !$Current.IsDevelopmentMode) { throw }
    }

    $previousRuntime = Get-RegisteredRuntime $Current
    $parent = [IO.Path]::GetDirectoryName($Runtime)
    if (!$previousRuntime -or [IO.Path]::GetDirectoryName($previousRuntime) -ine $parent -or
        [IO.Path]::GetFileName($previousRuntime) -cnotmatch '^[a-f0-9]{40}$') {
        throw 'Windows 找到另一份开发注册。请从原安装位置打开或移除该开发版。 Windows found a different development registration.'
    }
    $previousManifest = Join-Path $previousRuntime 'AppxManifest.xml'
    $identityName = 'VNUpscaler.Player'
    $previousIdentity = ([xml][IO.File]::ReadAllText($previousManifest)).Package.Identity
    if ($previousIdentity.Name -cne $identityName -or $previousIdentity.Publisher -cne 'CN=VN Upscaler' -or
        [version]$previousIdentity.Version -ne [version]$Current.Version) {
        throw 'The existing development manifest differs from the registered player.'
    }

    $previousImages = @(
        (Join-Path $previousRuntime 'VnUpscaler.exe'),
        (Join-Path $previousRuntime 'ui\VnUpscaler.WinUI.exe')
    )
    if (Get-Process -Name VnUpscaler,VnUpscaler.WinUI -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -in $previousImages }) {
        throw '请从系统托盘退出正在运行的 Illusory Body，再继续更新。 Exit Illusory Body from the notification area before updating.'
    }

    # Windows cannot register a signed identity over an unpackaged development
    # identity. Preserve that same user's app data while switching the registration.
    Remove-AppxPackage -Package $Current.PackageFullName -PreserveApplicationData -ErrorAction Stop
    try {
        Add-AppxPackage -Path $Identity -ExternalLocation $Runtime -ErrorAction Stop
    } catch {
        $installFailure = $_
        if (!(Get-PlayerPackage)) {
            try {
                Add-AppxPackage -Register $previousManifest -ErrorAction Stop
            } catch {
                throw "签名版安装失败。播放器数据已保留，可以重试安装。 Signed setup failed. Player data was preserved. $($installFailure.Exception.Message)"
            }
        }
        throw $installFailure
    }
}

function Install-LaunchShortcut {
    param([string] $Entry, [string] $Runtime, [string] $Directory)
    $path = Join-Path $Directory 'Illusory Body.lnk'
    $current = Get-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
    if ($current -and ($current.PSIsContainer -or ($current.Attributes -band [IO.FileAttributes]::ReparsePoint))) {
        throw "Invalid shortcut location: $path"
    }
    if (!$current) {
        if (!('VnSetupShortcut' -as [type])) {
            Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Text;

public static class VnSetupShortcut
{
    [ComImport, Guid("000214F9-0000-0000-C000-000000000046"),
        InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IShellLink
    {
        [PreserveSig] int GetPath(StringBuilder path, int capacity, IntPtr findData, uint flags);
        [PreserveSig] int GetIDList(out IntPtr list);
        [PreserveSig] int SetIDList(IntPtr list);
        [PreserveSig] int GetDescription(StringBuilder value, int capacity);
        [PreserveSig] int SetDescription([MarshalAs(UnmanagedType.LPWStr)] string value);
        [PreserveSig] int GetWorkingDirectory(StringBuilder value, int capacity);
        [PreserveSig] int SetWorkingDirectory([MarshalAs(UnmanagedType.LPWStr)] string value);
        [PreserveSig] int GetArguments(StringBuilder value, int capacity);
        [PreserveSig] int SetArguments([MarshalAs(UnmanagedType.LPWStr)] string value);
        [PreserveSig] int GetHotkey(out ushort value);
        [PreserveSig] int SetHotkey(ushort value);
        [PreserveSig] int GetShowCmd(out int value);
        [PreserveSig] int SetShowCmd(int value);
        [PreserveSig] int GetIconLocation(StringBuilder value, int capacity, out int index);
        [PreserveSig] int SetIconLocation([MarshalAs(UnmanagedType.LPWStr)] string value, int index);
    }

    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern int SHParseDisplayName(string name, IntPtr bindContext, out IntPtr list,
        uint attributeMask, out uint attributes);

    public static void Create(string applicationEntry, string path, string icon = null)
    {
        IntPtr list;
        uint attributes;
        Marshal.ThrowExceptionForHR(SHParseDisplayName(applicationEntry, IntPtr.Zero, out list, 0, out attributes));
        try
        {
            var link = Activator.CreateInstance(Type.GetTypeFromCLSID(new Guid("00021401-0000-0000-C000-000000000046")));
            try
            {
                Marshal.ThrowExceptionForHR(((IShellLink)link).SetIDList(list));
                if (icon != null) Marshal.ThrowExceptionForHR(((IShellLink)link).SetIconLocation(icon, 0));
                ((IPersistFile)link).Save(path, true);
            }
            finally { Marshal.ReleaseComObject(link); }
        }
        finally { Marshal.FreeCoTaskMem(list); }
    }
}
"@
        }
        $theme = Get-ItemPropertyValue -LiteralPath 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize' -Name SystemUsesLightTheme -ErrorAction SilentlyContinue
        $icon = Join-Path $Runtime $(if ($theme -eq 1) { 'Brand\AppIcon.light.ico' } else { 'Brand\AppIcon.dark.ico' })
        [VnSetupShortcut]::Create($Entry, $path, $icon)
    }

    $record = Join-Path $Runtime 'ShellShortcut.path'
    $temporary = Join-Path $Runtime ('.shortcut-' + [guid]::NewGuid().ToString('N') + '.tmp')
    try {
        [IO.File]::WriteAllText($temporary, $path, [Text.UTF8Encoding]::new($false))
        $existing = Get-Item -LiteralPath $record -Force -ErrorAction SilentlyContinue
        if ($existing) {
            if ($existing.PSIsContainer -or ($existing.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
                throw 'Unexpected shortcut registration path.'
            }
            [IO.File]::Replace($temporary, $record, [NullString]::Value)
        } else {
            [IO.File]::Move($temporary, $record)
        }
    } finally {
        if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary -ErrorAction SilentlyContinue }
    }
}

function Get-PlayerPackage {
    Get-AppxPackage -Name VNUpscaler.Player | Where-Object { $_.PackageFamilyName -ceq 'VNUpscaler.Player_mr0h90p6xb9sy' }
}

$source = $PSScriptRoot
$runtimeManifest = Join-Path $source 'BUILD-MANIFEST.json'
$manifest = Get-Content -LiteralPath $runtimeManifest -Raw | ConvertFrom-Json
if ($manifest.runtime_isolation -ne 'Win32 app isolation' -or $manifest.writable_volume_policy -cne 'NTFS' -or
    $manifest.source_commit -notmatch '^[a-f0-9]{40}$' -or @($manifest.files.PSObject.Properties).Count -eq 0) {
    throw 'Invalid release manifest.'
}
$minimumWindows = $manifest.minimum_windows_file_isolation
if ($minimumWindows -cnotmatch '^10\.0\.[1-9][0-9]{0,6}\.0$') { throw 'Invalid Windows isolation requirement.' }
$windows = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
if ($windows.CurrentBuildNumber -cnotmatch '^[1-9][0-9]{0,6}$' -or
    [version]("10.0.$($windows.CurrentBuildNumber).0") -lt [version]$minimumWindows) {
    throw 'Illusory Body 需要 Windows 11 24H2 或更新版本。 Illusory Body requires Windows 11, version 24H2 or later.'
}
foreach ($drive in [IO.DriveInfo]::GetDrives()) {
    if ($drive.DriveType -eq [IO.DriveType]::CDRom -or
        ($drive.DriveType -eq [IO.DriveType]::Removable -and !$drive.IsReady)) { continue }
    if (!$drive.IsReady -or $drive.DriveType -eq [IO.DriveType]::Network -or $drive.DriveFormat -cne 'NTFS') {
        throw "无法验证磁盘 $($drive.Name) 的游戏文件隔离。当前安装要求 NTFS。 File isolation for $($drive.Name) could not be verified. Installation requires NTFS."
    }
}
$data = [Environment]::GetFolderPath('LocalApplicationData')
$runtime = Join-Path $data ('VNUpscaler\Runtime\' + $manifest.source_commit)
$volume = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($runtime))
if ($volume.DriveFormat -ne 'NTFS') { throw 'Windows requires an NTFS installation directory.' }
$members = @(foreach ($entry in $manifest.files.PSObject.Properties) {
    $name = $entry.Name
    if ([IO.Path]::IsPathRooted($name) -or $name.Contains(':') -or $name.Contains('\') -or
        ($name.Split('/') | Where-Object { $_ -in @('', '.', '..') -or $_ -ne $_.TrimEnd(' ', '.') })) {
        throw "Invalid package member: $name"
    }
    $from = Join-Path $source $name
    if ((Get-FileHash -LiteralPath $from -Algorithm SHA256).Hash -ne $entry.Value) {
        throw "Release checksum failed: $name"
    }
    # Only runtime members are eligible for installation in this fixed, application-owned tree.
    if ($name -in @('AppxManifest.xml', 'Logo.png', 'VnUpscaler.exe', 'resources.pri',
            'Microsoft.UI.Xaml/Assets/map.html', 'Microsoft.UI.Xaml/Assets/NoiseAsset_256x256_PNG.png') -or
        $name.StartsWith('Brand/') -or $name.StartsWith('ui/') -or $name.StartsWith('effects/') -or $name.StartsWith('compiled-effects/')) {
        @{ Source = $from; Parts = $name.Split('/'); Hash = $entry.Value }
    }
})

$appxFile = $manifest.files.PSObject.Properties['AppxManifest.xml']
if (!$appxFile) { throw 'The Windows package manifest is missing.' }
$package = [xml][IO.File]::ReadAllText((Join-Path $source $appxFile.Name))
if ($package.Package.Dependencies.TargetDeviceFamily.MinVersion -cne $minimumWindows) {
    throw 'Package and runtime minimum Windows versions differ.'
}
$requestedVersion = [version]$package.Package.Identity.Version
$identityPath = Join-Path $source 'VnUpscaler.Identity.msix'
$signedInstall = Test-Path -LiteralPath $identityPath
if ($signedInstall) {
    $file = Get-Item -LiteralPath $identityPath -Force
    if ($file.PSIsContainer -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Invalid signed MSIX identity file.'
    }
    Assert-IdentityPackage $identityPath $package (Get-FileHash -LiteralPath $runtimeManifest -Algorithm SHA256).Hash
}
$expectedDevelopmentMode = !$signedInstall
$current = Get-PlayerPackage
$matchingRegistration = $current -and (Get-RegisteredRuntime $current) -ieq $runtime -and
    $current.IsDevelopmentMode -eq $expectedDevelopmentMode
if ($current -and !$matchingRegistration -and [version]$current.Version -ge $requestedVersion) {
    throw "当前已安装版本 $($current.Version)。更新需要版本号更高的安装包。 The installed version is $($current.Version). Use a newer package to update it."
}

$inventoryFile = $manifest.files.PSObject.Properties['VnVolumeInventory.exe']
if (!$inventoryFile) { throw 'The package volume inventory is missing.' }
$inventory = Join-Path $source $inventoryFile.Name
Assert-RuntimeFile $inventory $inventoryFile.Value
$volumeLines = @(& $inventory)
$inventoryCode = $LASTEXITCODE
if ($inventoryCode -ne 0 -or $volumeLines.Count -lt 2 -or $volumeLines[0] -cne 'VN-NTFS-VOLUMES-3') {
    throw "Windows 磁盘无法通过文件隔离检查。检查码 $inventoryCode。 File isolation verification failed for a Windows volume."
}

foreach ($dir in @((Join-Path $data 'VNUpscaler'), (Join-Path $data 'VNUpscaler\Runtime'), $runtime)) {
    $item = New-Item -ItemType Directory -Force -Path $dir
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Unexpected installation link: $dir" }
}

foreach ($member in $members) {
    $parts = $member.Parts
    $dir = $runtime
    for ($i = 0; $i -lt $parts.Length - 1; ++$i) {
        $dir = Join-Path $dir $parts[$i]
        $item = New-Item -ItemType Directory -Force -Path $dir
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Unexpected installation link: $dir" }
    }
    $to = Join-Path $dir $parts[-1]
    Install-RuntimeFile $member.Source $to $member.Hash
}
Write-VolumeReceipt $runtime $volumeLines

$user = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$registration = [Threading.Mutex]::new($false, "Local\VNUpscaler.Player.Install.$user")
$ownsRegistration = $false
try {
    try {
        $ownsRegistration = $registration.WaitOne([TimeSpan]::FromSeconds(30))
    } catch [Threading.AbandonedMutexException] {
        $ownsRegistration = $true
    }
    if (!$ownsRegistration) {
        throw '另一项 Illusory Body 安装正在运行。 Another Illusory Body setup is running.'
    }
    $current = Get-PlayerPackage
    $matchingRegistration = $current -and (Get-RegisteredRuntime $current) -ieq $runtime -and
        $current.IsDevelopmentMode -eq $expectedDevelopmentMode
    if (!$matchingRegistration) {
        if ($current -and [version]$current.Version -ge $requestedVersion) {
            throw "当前已安装版本 $($current.Version)。更新需要版本号更高的安装包。 The installed version is $($current.Version). Use a newer package to update it."
        }
        if ($signedInstall) {
            Install-SignedIdentity $identityPath $runtime $current
        } else {
            Add-AppxPackage -Register (Join-Path $runtime 'AppxManifest.xml') -ErrorAction Stop
        }
    }
    $installed = Get-PlayerPackage
    if (!$installed -or (Get-RegisteredRuntime $installed) -ine $runtime -or
        $installed.IsDevelopmentMode -ne $expectedDevelopmentMode -or [version]$installed.Version -ne $requestedVersion) {
        throw 'Windows did not register the expected player.'
    }
} finally {
    if ($ownsRegistration) { $registration.ReleaseMutex() }
    $registration.Dispose()
}

$entry = "shell:AppsFolder\$($installed.PackageFamilyName)!Player"
if ($CreateShortcut) { Install-LaunchShortcut $entry $runtime (Split-Path -Parent $source) }
Write-Output $entry
