# Verified build-tool recovery

These tools stage dependencies for the isolated checkout. The native host builds with the existing C++ tooling. WinUI uses the pinned .NET SDK and the self-contained Windows App SDK component.

## Input kernel

The native solution targets Windows MSVC. Install a Rust toolchain with the
matching target on the build machine (tested with Rust 1.100.1 and
`x86_64-pc-windows-msvc`). Set `IB_RUSTC` to an absolute rustc.exe path if it
is outside PATH. The build compiles `src/ib-core` into one COFF object. It
requires no crates from the network or Rust installation on a player's PC.

~~~powershell
cargo test --manifest-path src/ib-core/Cargo.toml --offline --locked --release
cargo clippy --manifest-path src/ib-core/Cargo.toml --offline --locked --all-targets -- -D warnings
msbuild tools/InputTests/InputTests.vcxproj -p:Configuration=Release -p:Platform=x64 -p:TrackFileAccess=false
.\artifacts\input-tests\InputTests.exe --input-core
~~~

## Core regression checks

For a workstation in use, start with the checks that leave the desktop pointer alone.

~~~powershell
pwsh -NoProfile -File tools/build/Test-Core.ps1 -InputCoreOnly -Graphics
~~~

Omit `-InputCoreOnly` only on a dedicated test desktop. The full input suite
moves the system pointer and requires exclusive use of the desktop. Report
the two runs separately.

Run the script from an x64 Developer
PowerShell after restoring the version of WIL in `src/Magpie.Core/packages.config`.
Use the same Rust toolchain for Cargo and the native build. The script checks
formatting, runs the release Rust tests and Clippy offline, then rebuilds the
x64 input tests with file tracking disabled. Both modes check the C ABI,
message-only windows, renderer startup and shutdown, WinRT dispatchers and
bounded capture retirement. The native test outputs stay in `work/core-tests`.

Add `-Graphics` to test frame transfer, fences, resize and pixel readback on
each local hardware adapter and WARP. These checks use synthetic frames.
Testing the actual shader chain, remote clients, hardware input and live
capture requires separate runs. See the [graphics lab](../shader_tests/README.md).

## Native x64 portable archives

With the existing E-local build dependencies restored, commit the source files
and run the packager from the checkout. It compiles into new output and object
directories, includes the exact source snapshot and resolved dependency notices,
and verifies SHA-256 of each archived runtime member. Extract the complete
runtime ZIP, follow the [Windows registration instructions](../../docs/PORTABLE-START.md), and open VN Upscaler from Start. The packager builds the WinUI 3 frontend. Set `--dotnet` when the .NET SDK in `src/VnUpscaler.WinUI/global.json` is found outside `PATH`. The build uses a locked restore on the checkout drive.

~~~powershell
python -B .\tools\build\package_native.py --out E:\VN-Upscaler\artifacts\package-test
python -B .\tools\build\package_native.py --verify E:\VN-Upscaler\artifacts\package-test
~~~

A Windows installation with Developer Mode off uses a signed external identity
package. Build it from the verified archive pair with the Windows SDK.

~~~powershell
python -B .\tools\build\package_identity.py --release E:\VN-Upscaler\artifacts\package-test --output E:\VN-Upscaler\artifacts\signed\VnUpscaler.Identity.msix --makeappx $makeAppx
~~~

Sign the generated MSIX with a trusted certificate whose subject matches the
manifest publisher. Select SHA-256 and verify the signed package before
distribution. Ship the signed MSIX alongside the runtime ZIP. Put it beside
`Register-Player.ps1` when installing. The identity package records the SHA-256
of the runtime's build manifest and Windows validates its signature during
registration. [External location packages](https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/grant-identity-to-nonpackaged-apps)

To build the frontend beside an existing native development candidate, specify a new `ui` directory under that candidate.

~~~powershell
.\tools\build\Build-WinUI.ps1 -Output E:\VN-Upscaler\artifacts\native-x64\ui
~~~

The optional research archive contains the two original artwork inputs and curated measured data. Build it after reproducing the recorded studies, then verify it without opening any app.

~~~powershell
python -B .\tools\build\package_research.py --out E:\VN-Upscaler\artifacts\package-test\VN-Upscaler-research-data.zip --roi E:\VN-Upscaler\work\roi-dialogue\budget-v2\roi-dialogue.json
python -B .\tools\build\package_research.py --verify E:\VN-Upscaler\artifacts\package-test\VN-Upscaler-research-data.zip
~~~

Native builds disable MSBuild file tracking on every volume. This prevents its
suspended helper processes from accumulating. The development helper runs MSVC
serially on exFAT and for fresh builds. Existing callers can still use
`-DisableCompilerTracking` to request serial compilation.

## Conan kuba-zip 0.3.2

ConanCenter revision ba1b74a465ed339e1a309840b21d7f36 expects SHA-256 0c33740aec7a3913bca07df360420c19cac5e794e0f602f14f798cb2e6f710e5. The official tag URL delivered ebf489143d89761bec01353d2b3ea74b136ee5426a91a8b5bfbc0b685e49af7b on the tested host. The recovery script verifies the archive commit, each of its 31 regular file members, and executable bits against the complete upstream v0.3.2 Git tree. It rejects extra, missing, sparse, linked or unsafe entries. [Upstream tag](https://github.com/kuba--/zip/releases/tag/v0.3.2) · [ConanCenter recipe](https://github.com/conan-io/conan-center-index/blob/master/recipes/kuba-zip/all/conandata.yml)

The E-local Conan home must already have the canonical ConanCenter recipe. Use the cache path reported by Conan if its generated folder differs.

~~~powershell
$env:CONAN_HOME = 'E:\VN-Upscaler\work\conan'
$env:Path = 'E:\VN-Upscaler\work\build-venv\Scripts;' + $env:Path
git clone --bare --depth 1 --branch v0.3.2 https://github.com/kuba--/zip.git .\work\kuba-tag-v0.3.2.git
curl.exe --location --fail --output .\work\kuba-tag-v0.3.2.tar.gz https://codeload.github.com/kuba--/zip/tar.gz/v0.3.2
$recipe = conan cache path 'kuba-zip/0.3.2#ba1b74a465ed339e1a309840b21d7f36'
python .\tools\build\prepare-kuba-zip.py --tag-repo .\work\kuba-tag-v0.3.2.git --archive .\work\kuba-tag-v0.3.2.tar.gz --recipe $recipe --output .\work\conan-recipe-kuba-zip-verified --download-cache .\work\conan-sources
conan export .\work\conan-recipe-kuba-zip-verified --version=0.3.2
~~~

Set core.sources:download_cache to E:\VN-Upscaler\work\conan-sources in that Conan home's global.conf. The derived recipe revision cb957766414be9917f037a4325528853 was selected with the project's --update option and built successfully. Check the resolved revision in the build log, especially if ConanCenter publishes a newer recipe. An original standalone target run wrote generators under E:\obj due to its default SolutionDir. Supply the E checkout SolutionDir when building individual targets. [Conan source backups](https://docs.conan.io/2.29/devops/backup_sources/sources_backup.html)

## Original WinUI app on a host missing UWP tooling

The installed VS 18.4 Build Tools catalog provided the signed Windows.Build and UWP base/x64 VSIX payloads, plus the VCLibs Desktop cabinet. The preparation script checks SHA-256 from the catalog, assembles the required VC MSBuild targets in E, and stages only the Release x64 VCLibs SDK files. It does not install the VSIX, MSI or Appx files.

~~~powershell
python .\tools\build\prepare-vs-uwp.py --catalog 'C:\ProgramData\Microsoft\VisualStudio\Packages\_Instances\94f1ba3f\catalog.json' --vs-root 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools' --output .\work\vs-build-payload

$payload = 'E:\VN-Upscaler\work\vs-build-payload'
$vc = "$payload\Contents\MSBuild\Microsoft"
$appx = "$vc\VisualStudio\v18.0\AppxPackage"
$build = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
$appOptions = @(
    '/p:Configuration=Release'
    '/p:Platform=x64'
    '/p:BuildProjectReferences=false'
    '/p:SolutionDir=E:\VN-Upscaler\'
    '/p:OutBaseDir=E:\VN-Upscaler\artifacts\magpie-ui-x64\'
    "/p:VCTargetsPath=$vc\VC\v180\"
    "/p:MsAppxPackageTargets=$appx\Microsoft.AppxPackage.Targets"
    "/p:AppxMSBuildToolsPath=$appx\"
    "/p:_CppCommonExtensionTargets=$vc\WindowsXaml\v18.0\Microsoft.Windows.UI.Xaml.CPP.Targets"
    "/p:SDKExtensionDirectoryRoot=$payload%3BC:\Program Files (x86)\Windows Kits\10%3BC:\Program Files (x86)\Microsoft SDKs\Windows Kits\10"
)
& $build .\src\Magpie\Magpie.vcxproj @appOptions
~~~

On the installed SDK 10.0.26100.7705, the staged inputs passed SDK discovery and enabled genuine MakePri and WinMD generation. MarkupCompilePass1 still returned WMC9999 with the message "Value cannot be null. Parameter name: name". No WinUI executable resulted. An older VS XAML task failed because it lacks XamlResourceMapName support. The newer 26100.9457 BuildTools NuGet package contains no XAML compiler. The latest full 26100 SDK remains a separate candidate for that build path. [VS Build Tools workload IDs](https://learn.microsoft.com/en-us/visualstudio/install/workload-component-id-vs-build-tools?view=vs-2026) · [VCLibs Desktop SDK](https://learn.microsoft.com/en-us/troubleshoot/developer/visualstudio/cpp/libraries/c-runtime-packages-desktop-bridge) · [Windows SDK downloads](https://learn.microsoft.com/en-us/windows/apps/windows-sdk/downloads)
