"""Build a committed VN Upscaler revision and archive its Windows x64 payload."""

import argparse
import os
from codecs import BOM_UTF8
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import posixpath
import re
import stat
import subprocess
import tempfile
import time
from urllib.parse import unquote, urlsplit
from xml.etree import ElementTree
from zipfile import BadZipFile, ZIP_DEFLATED, ZipFile, ZipInfo


REPO = Path(__file__).resolve().parents[2]
SOURCE_PATHS = ("Directory.Build.props", "Directory.Build.rsp", "Magpie.slnx", "src", "tools/build", "docs", "LICENSE")
BASELINE = "1a6f6c60cbd448b0e303e704f1225f0a4f3254ce"
BUILD_PROJECTS = "obj/x64/Release/_ConanDeps/Magpie"
PLAYER_FILES = ("AppxManifest.xml", "Logo.png", "Register-Player.ps1")
PACKAGE_UI_ASSETS = (
    "Microsoft.UI.Xaml/Assets/map.html",
    "Microsoft.UI.Xaml/Assets/NoiseAsset_256x256_PNG.png",
)
APP_ICON_SIZES = (16, 20, 24, 30, 32, 36, 40, 48, 60, 64, 72, 80, 96, 256)
BRAND_FILES = {
    "Brand/AppList.png", "Brand/Tile.png", "Brand/Tile_altform-colorful_theme-light.png",
    "Brand/Mark.png", "Brand/AppIcon.dark.ico", "Brand/AppIcon.light.ico",
    *(f"Brand/AppList.targetsize-{size}{variant}.png" for size in APP_ICON_SIZES
      for variant in ("", "_altform-unplated", "_altform-lightunplated")),
}
BUNDLED_EFFECTS = {
    "Anime4K#Anime4K_Upscale_Denoise_L_0000",
    "Anime4K#Anime4K_Upscale_Denoise_L_0002",
    "Bicubic_0003",
}
WARP_BUNDLED_EFFECTS = {
    "Anime4K#Anime4K_Upscale_S_0000",
    "Anime4K#Anime4K_Upscale_S_0002",
    "Bicubic_0000",
    "Bicubic_0002",
}
ENHANCED_ANIME4K_BUNDLED_EFFECTS = {
    "Anime4K#Anime4K_Upscale_Denoise_VL_0000",
    "Anime4K#Anime4K_Upscale_Denoise_VL_0002",
    "Anime4K#Anime4K_Upscale_Denoise_UL_0000",
    "Anime4K#Anime4K_Upscale_Denoise_UL_0002",
}
LANCZOS_BUNDLED_EFFECTS = {"Lanczos_0000", "Lanczos_0002"}
VN_OUTPUT_FIT_BUNDLED_EFFECTS = {"VisualNovel#VnOutputFit_0000", "VisualNovel#VnOutputFit_0002"}
REGIONAL_BUNDLED_EFFECTS = {
    f"{model}_{flags:04x}"
    for model in (
        "Anime4K#Anime4K_Upscale_Denoise_L",
        "Anime4K#Anime4K_Upscale_Denoise_VL",
        "Anime4K#Anime4K_Upscale_Denoise_UL",
        "CuNNy2#CuNNy-4x16-NVL",
        "Bicubic",
    )
    for flags in (0x8, 0xa)
} | {"Bicubic_000b", "VisualNovel#VnOutputFit_000a"}
FILE_ISOLATION_PATH = "src/VnUpscaler.Player/Win32Isolation.props"
GUIDES = ("docs/VN-Upscaler.md", "docs/COMPATIBILITY.md", "docs/UU-REMOTE.md", "docs/ARCHITECTURE.md")
GUIDE_LINK = re.compile(r"\[([^\[\]\n]+)\]\(([^()\s]+)\)")
CHECKSUM_LINE = re.compile(r"([0-9a-f]{64})  (VN-Upscaler-([0-9a-f]{12})-(x64|source)\.zip)")
WINUI_REQUIRED = {
    "ui/VnUpscaler.WinUI.exe", "ui/VnUpscaler.WinUI.dll", "ui/VnUpscaler.WinUI.pri",
    "ui/VnUpscaler.WinUI.deps.json", "ui/VnUpscaler.WinUI.runtimeconfig.json", "ui/App.xbf", "ui/MainWindow.xbf",
    "ui/coreclr.dll", "ui/hostfxr.dll", "ui/Microsoft.ui.xaml.dll", "ui/Microsoft.WinUI.dll",
}


def git(*arguments):
    return subprocess.check_output(["git", "-c", f"safe.directory={REPO.as_posix()}", *arguments], cwd=REPO)


def require_installer_encoding(script):
    if not script.startswith(BOM_UTF8):
        raise ValueError("The installer must use UTF-8 with a BOM for Windows PowerShell 5.1")
    script.decode("utf-8-sig")


def committed_snapshot():
    changes = git("status", "--porcelain", "-z", "--untracked-files=normal", "--", *SOURCE_PATHS)
    if changes:
        first = changes.split(b"\0", 1)[0].decode("utf-8", errors="replace")
        raise ValueError(f"Commit the native source before packaging (first changed path: {first})")
    revision = git("rev-parse", "--verify", "HEAD").decode("ascii").strip()
    date = int(git("show", "-s", "--format=%ct", revision))
    return revision, date


def digest(data):
    return hashlib.sha256(data).hexdigest()


def windows_file_isolation_policy(properties):
    project = ElementTree.fromstring(properties)
    minimum = project.findtext("{*}PropertyGroup/{*}VnFileIsolationMinBuild")
    if minimum is not None:
        if not re.fullmatch(r"[1-9][0-9]{0,6}", minimum) or int(minimum) < 26100:
            raise ValueError("Invalid minimum Windows build for Win32 app isolation")
        return {"minimum_windows_file_isolation": f"10.0.{minimum}.0"}

    versions = project.findtext("{*}PropertyGroup/{*}VnFileIsolationVersions")
    if versions is not None:
        pair = r"\{([1-9][0-9]{0,6}),([1-9][0-9]{0,6})\}"
        if not re.fullmatch(rf"{pair}(?:,{pair})*", versions):
            raise ValueError("Invalid Windows file isolation verification versions")
        verified = [f"10.0.{build}.{revision}" for build, revision in re.findall(pair, versions)]
        if len(set(verified)) != len(verified):
            raise ValueError("Duplicate Windows file isolation verification version")
        return {"verified_windows_file_isolation": verified}
    # Earlier portable releases recorded a single verified revision.
    version = [project.findtext(f"{{*}}PropertyGroup/{{*}}VnFileIsolation{part}", "")
               for part in ("Build", "Revision")]
    if any(not re.fullmatch(r"[1-9][0-9]{0,6}", value) for value in version):
        raise ValueError("Invalid Windows file isolation verification version")
    return {"verified_windows_file_isolation": ".".join(("10", "0", *version))}


def conan_notices():
    requirements = (REPO / "src/Magpie/conanfile.txt").read_text(encoding="utf-8")
    for line in requirements.split("[requires]", 1)[-1].split("[", 1)[0].strip().splitlines():
        package, version = line.strip().split("/", 1)
        folder = REPO / BUILD_PROJECTS
        patterns = (f"conan_{package}_vars_release_x64.props", f"conan_{package}_*_vars_release_x64.props")
        roots = {
            Path(item.text).resolve()
            for pattern in patterns for project in folder.glob(pattern)
            for item in ElementTree.parse(project).getroot().iter()
            if item.tag.endswith("RootFolder") and item.text
        }
        if len(roots) != 1:
            raise ValueError(f"Cannot identify the exact resolved build package for {package}/{version}")
        location = roots.pop() / "licenses"
        yield f"Conan/{package}-{version}", location


def dependency_notices():
    entries = list(conan_notices())
    for item in ElementTree.parse(REPO / "src/Magpie.Core/packages.config").getroot():
        label = f"{item.attrib['id']}.{item.attrib['version']}"
        entries.append((f"NuGet/{label}", REPO / "packages" / label))
    payload = {}
    for label, location in entries:
        if not location.resolve().is_relative_to(REPO):
            raise ValueError(f"Dependency package resolves outside the checkout: {label}")
        texts = [path for path in location.iterdir() if path.is_file()
                 and path.name.casefold().startswith(("license", "unlicense", "notice", "copying"))]
        if not texts:
            raise ValueError(f"Missing upstream license in {label}: {location}")
        for path in texts:
            payload[f"licenses/{label}/{path.name}"] = path.read_bytes()
    return payload


def add_bytes(archive, name, data, timestamp):
    item = ZipInfo(name, timestamp)
    item.create_system = 3
    item.external_attr = 0o100644 << 16
    archive.writestr(item, data, compress_type=ZIP_DEFLATED, compresslevel=6)


def runtime_guides(source, source_root):
    result = {"VN-Upscaler.md": source.read(f"{source_root}/docs/PORTABLE-START.md")}
    available = {name.removeprefix(f"{source_root}/") for name in source.namelist()}
    pending = list(GUIDES)

    while pending:
        path = pending.pop()
        if path in result:
            continue
        directory = posixpath.dirname(path)
        guide = source.read(f"{source_root}/{path}").decode("utf-8")

        def link(match):
            label, href = match.groups()
            url = urlsplit(href)
            if url.scheme or url.netloc or not url.path:
                return match[0]
            destination = posixpath.normpath(posixpath.join(directory, unquote(url.path)))
            if destination == "docs/PORTABLE-START.md":
                return f"[{label}]({posixpath.relpath('VN-Upscaler.md', directory)})"
            if destination.startswith(("work/", "artifacts/")):
                return f"{label}（开发目录 `{destination}`）"
            if destination.startswith(("docs/", "tools/")) and destination.endswith(".md") and destination in available:
                pending.append(destination)
                return match[0]
            if destination in available:
                return f"{label}（源码包 `{destination}`）"
            return match[0]

        result[path] = GUIDE_LINK.sub(link, guide).encode("utf-8")
    return result


def verify_recorded_asset(source, source_root, name, data):
    source_name = name
    if name.startswith("effects/"):
        source_name = str(PurePosixPath("src/Effects") / name.removeprefix("effects/"))
    archived = source.read(f"{source_root}/{source_name}")
    if PurePosixPath(name).suffix in (".hlsl", ".hlsli", ".txt") or name == "LICENSE":
        data, archived = (value.replace(b"\r\n", b"\n") for value in (data, archived))
    if data != archived:
        raise ValueError(f"Runtime asset differs from its recorded source: {name}")


def package_resource_index(members, workspace):
    sdk = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
    makepri = sdk / "Windows Kits/10/bin/10.0.26100.0/x64/makepri.exe"
    with tempfile.TemporaryDirectory(prefix="package-resources-", dir=workspace) as directory:
        work = Path(directory)
        project = work / "project"
        project.mkdir()
        for name in ("AppxManifest.xml", "Logo.png", *(name for name in sorted(BRAND_FILES) if name.endswith(".png"))):
            asset = project / name
            asset.parent.mkdir(parents=True, exist_ok=True)
            asset.write_bytes(members[name])

        # A package PRI takes precedence over the module PRI. Import the original
        # WinUI resources, including the embedded XBF, alongside the shell icons.
        (project / "VnUpscaler.WinUI.pri").write_bytes(members["ui/VnUpscaler.WinUI.pri"])
        config = work / "priconfig.xml"
        subprocess.run([makepri, "createconfig", "/cf", config, "/dq", "en-US", "/pv", "10.0.0"], check=True)
        configuration = ElementTree.parse(config)
        split = configuration.getroot().find("packaging")
        if split is not None:
            configuration.getroot().remove(split)
        configuration.write(config, encoding="utf-8", xml_declaration=True)

        index = work / "resources.pri"
        subprocess.run([makepri, "new", "/pr", project, "/cf", config,
                        "/mn", project / "AppxManifest.xml", "/of", index], check=True)
        return index.read_bytes()


def runtime_files(candidate, source_archive, source_root):
    native = ("VnUpscaler.exe", "VnVolumeInventory.exe")
    names = (*native, "LICENSE")
    members = {name: (candidate / name).read_bytes() for name in names}
    if any(members[name][:2] != b"MZ" for name in native):
        raise ValueError("A staged executable is not a Windows PE file")
    for effect in sorted((candidate / "effects").rglob("*")):
        if effect.is_file():
            name = effect.relative_to(candidate).as_posix()
            members[name] = effect.read_bytes()
    if not any(name.startswith("effects/") for name in members):
        raise ValueError("The build candidate did not stage any runtime effects")
    with ZipFile(io.BytesIO(source_archive)) as source:
        for name, built in members.items():
            if name in native:
                continue
            verify_recorded_asset(source, source_root, name, built)
        members.update(runtime_guides(source, source_root))
        for name in PLAYER_FILES:
            members[name] = source.read(f"{source_root}/src/VnUpscaler.Player/{name}")
        for name in BRAND_FILES:
            asset = f"{source_root}/src/VnUpscaler.Player/{name}"
            if asset in source.namelist():
                members[name] = source.read(asset)
    for compiled in (candidate / "compiled-effects").iterdir():
        members[f"compiled-effects/{compiled.name}"] = compiled.read_bytes()
    members.update(dependency_notices())
    gui = candidate / "ui"
    if gui.is_dir():
        for file in sorted(gui.rglob("*")):
            if file.is_file() and file.suffix.casefold() != ".pdb":
                members[file.relative_to(candidate).as_posix()] = file.read_bytes()
        if not WINUI_REQUIRED.issubset(members):
            raise ValueError(f"Missing self-contained WinUI files: {sorted(WINUI_REQUIRED - members.keys())}")
        if BRAND_FILES.issubset(members):
            for name in PACKAGE_UI_ASSETS:
                members[name] = members[f"ui/{name}"]
            members["resources.pri"] = package_resource_index(members, candidate.parent)
    return members


def verify_hashes(directory):
    choices = {}
    for line in (directory / "SHA256SUMS.txt").read_text(encoding="ascii").splitlines():
        match = CHECKSUM_LINE.fullmatch(line)
        if not match:
            raise ValueError("Unexpected entry in SHA256SUMS.txt")
        expected_hash, filename, commit, kind = match.groups()
        if kind in choices:
            raise ValueError(f"Duplicate package type: {kind}")
        path = directory / filename
        with path.open("rb") as payload:
            if hashlib.file_digest(payload, "sha256").hexdigest() != expected_hash:
                raise ValueError(f"Archive checksum differs for {filename}")
        choices[kind] = (path, expected_hash, commit)
    if len(choices) != 2 or choices["x64"][2] != choices["source"][2]:
        raise ValueError("A runtime and source archive from the same revision are required")
    return choices


def verify_runtime_members(archive, manifest):
    if not isinstance(manifest, dict) or manifest.get("version") != 1 or manifest.get("architecture") != "Windows x64":
        raise ValueError("Unknown native build manifest")
    hashes = manifest.get("files")
    if not isinstance(hashes, dict):
        raise ValueError("Build manifest does not list its runtime files")
    entries = archive.infolist()
    names = {entry.filename for entry in entries}
    if len({name.casefold() for name in names}) != len(entries) or names != set(hashes) | {"BUILD-MANIFEST.json"}:
        raise ValueError("Archive contents do not match the manifest names")
    for entry in entries:
        name = entry.filename
        unsafe_part = any(part in ("", ".", "..") or part.rstrip(" .") != part for part in name.split("/"))
        if entry.is_dir() or stat.S_ISLNK(entry.external_attr >> 16) or unsafe_part or "\\" in name or ":" in name:
            raise ValueError(f"Unexpected runtime file path: {name}")
        if name in hashes:
            with archive.open(entry) as payload:
                if hashlib.file_digest(payload, "sha256").hexdigest() != hashes[name]:
                    raise ValueError(f"Runtime content checksum differs for {name}")
    if not {"VnUpscaler.exe", "LICENSE", "VN-Upscaler.md", *GUIDES}.issubset(names) or not any(
            name.startswith("effects/") and name.endswith(".hlsl") for name in names):
        raise ValueError("A required executable, license, guide or effect is missing")
    frontend = manifest.get("desktop_ui", "classic")
    if manifest.get("runtime_isolation") == "Win32 app isolation" or "AppxManifest.xml" in names:
        if not set(PLAYER_FILES).issubset(names) or frontend != "WinUI 3":
            raise ValueError("The isolated player requires its Windows package and WinUI.")
        xml = ElementTree.fromstring(archive.read("AppxManifest.xml"))
        uap18 = "{http://schemas.microsoft.com/appx/manifest/uap/windows10/18}"
        version = tuple(int(part) for part in xml.find("{*}Identity").get("Version").split("."))
        apps = xml.findall("{*}Applications/{*}Application")
        if version >= (0, 7, 87, 0):
            entry, app = apps
            if (entry.attrib != {"Id": "Player", "Executable": "VnUpscaler.exe",
                                 "EntryPoint": "Windows.FullTrustApplication"}
                    or entry.findall("{*}Extensions/*") or app.get("Id") != "IsolatedPlayer"
                    or app.find("{*}VisualElements").get("AppListEntry") != "none"):
                raise ValueError("Unexpected companion entry point")
        else:
            app, = apps
        if version >= (0, 7, 23, 0) and (manifest.get("writable_volume_policy") != "NTFS"
                                        or "VnVolumeInventory.exe" not in names):
            raise ValueError("The isolated player requires the NTFS writable-volume policy")
        if version >= (0, 7, 24, 0):
            require_installer_encoding(archive.read("Register-Player.ps1"))
        if version >= (0, 7, 25, 0):
            bundled_shaders = {}
            for entry in entries:
                if not entry.filename.startswith("compiled-effects/"):
                    continue
                variant, _, key = entry.filename.removeprefix("compiled-effects/").rpartition("_")
                if variant in bundled_shaders or not re.fullmatch("[0-9a-f]{16}", key) or not 64 <= entry.file_size <= 8 * 1024**2:
                    raise ValueError(f"Invalid bundled effect {entry.filename}")
                bundled_shaders[variant] = entry.filename
            expected_shaders = BUNDLED_EFFECTS | WARP_BUNDLED_EFFECTS if version >= (0, 7, 48, 0) else BUNDLED_EFFECTS
            if version >= (0, 7, 220, 0):
                expected_shaders |= ENHANCED_ANIME4K_BUNDLED_EFFECTS
            if version >= (0, 7, 222, 0):
                expected_shaders |= LANCZOS_BUNDLED_EFFECTS
            if version >= (0, 7, 228, 0):
                expected_shaders |= VN_OUTPUT_FIT_BUNDLED_EFFECTS
            if version >= (0, 7, 246, 0):
                expected_shaders |= REGIONAL_BUNDLED_EFFECTS
            if set(bundled_shaders) != expected_shaders:
                raise ValueError("The packaged shader variants do not match this version")
        required = {
            ("{http://schemas.microsoft.com/appx/manifest/uap/windows10/6}Capability", "graphicsCapture"),
            ("{http://schemas.microsoft.com/appx/manifest/uap/windows10/11}Capability", "graphicsCaptureProgrammatic"),
        }
        if version >= (0, 7, 214, 0):
            required.add(("{http://schemas.microsoft.com/appx/manifest/uap/windows10/11}Capability",
                          "graphicsCaptureWithoutBorder"))
        extension_valid = not app.findall("{*}Extensions/*")
        if version >= (0, 7, 7, 0):
            required.add(("{http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities}Capability",
                          "inputInjectionBrokered"))
        if (0, 7, 86, 0) <= version < (0, 7, 87, 0):
            desktop = "{http://schemas.microsoft.com/appx/manifest/desktop/windows10}"
            extensions = app.findall("{*}Extensions/*")
            extension_valid = (
                len(extensions) == 1 and extensions[0].tag == desktop + "Extension"
                and extensions[0].attrib == {"Category": "windows.fullTrustProcess", "Executable": "VnUpscaler.exe"}
                and len(extensions[0]) == 1 and extensions[0][0].tag == desktop + "FullTrustProcess"
                and not extensions[0][0].attrib and len(extensions[0][0]) == 0
            )
        if version >= (0, 7, 86, 0):
            required.add(("{http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities}Capability", "runFullTrust"))
        if version >= (0, 7, 223, 0):
            required.add(("{http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities}Capability",
                          "isolatedWin32-sysTrayIcon"))
            if not BRAND_FILES.issubset(names):
                raise ValueError("The Windows shell icon assets are incomplete")
        if version >= (0, 7, 227, 0):
            if "resources.pri" not in names or any(
                    name not in hashes or hashes[name] != hashes.get(f"ui/{name}") for name in PACKAGE_UI_ASSETS):
                raise ValueError("The Windows package resource index or its WinUI assets are incomplete")
        if (app.get(uap18 + "TrustLevel") != "appContainer" or app.get(uap18 + "RuntimeBehavior") != "appSilo"
                or app.get(uap18 + "EntryPoint") != "Isolated.App" or app.get("EntryPoint") is not None
                or app.get("Executable") != r"ui\VnUpscaler.WinUI.exe"
                or xml.findall("{*}Extensions/*") or not extension_valid
                or {(entry.tag, entry.get("Name")) for entry in xml.findall("{*}Capabilities/*")} != required):
            raise ValueError("Unexpected application entry point, isolation or capabilities")
    if frontend not in ("classic", "WinUI 3") or (frontend == "WinUI 3") != any(name.startswith("ui/") for name in names):
        raise ValueError("Runtime contents disagree with the declared interface")
    executables = ["VnUpscaler.exe"]
    if "VnVolumeInventory.exe" in names:
        executables.append("VnVolumeInventory.exe")
    if frontend == "WinUI 3":
        if not WINUI_REQUIRED.issubset(names) or not any(
                name.startswith("ui/licenses/Microsoft.NETCore.App.Runtime.win-x64/") and name.endswith("/THIRD-PARTY-NOTICES.TXT")
                for name in names):
            raise ValueError("A WinUI binary, XAML resource or license is missing")
        executables.append("ui/VnUpscaler.WinUI.exe")
    for name in executables:
        exe = archive.read(name)
        offset = int.from_bytes(exe[0x3c:0x40], "little")
        if len(exe) < 0x40 or exe[:2] != b"MZ" or exe[offset:offset + 6] != b"PE\0\0\x64\x86":
            raise ValueError(f"The runtime executable is not an AMD64 Windows PE: {name}")
    for guide in (name for name in names if name.endswith(".md") and not name.startswith("ui/")):
        for _, href in GUIDE_LINK.findall(archive.read(guide).decode("utf-8")):
            url = urlsplit(href)
            if not url.scheme and not url.netloc and url.path.endswith(".md"):
                target = posixpath.normpath(posixpath.join(posixpath.dirname(guide), unquote(url.path)))
                if target not in names:
                    raise ValueError(f"Guide target is missing: {guide} -> {target}")
    return names


def verify_release(directory):
    archives = verify_hashes(directory)
    runtime, runtime_hash, commit_prefix = archives["x64"]
    source, source_hash, _ = archives["source"]
    with ZipFile(runtime) as app, ZipFile(source) as checkout:
        manifest = json.loads(app.read("BUILD-MANIFEST.json"))
        entries = verify_runtime_members(app, manifest)
        revision = manifest.get("source_commit", "")
        if not isinstance(revision, str) or not re.fullmatch(r"[0-9a-f]{40}", revision) or not revision.startswith(commit_prefix):
            raise ValueError("Runtime revision disagrees with its package filename")
        if (manifest.get("source_archive") != source.name or manifest.get("source_archive_sha256") != source_hash or
                manifest.get("magpie_baseline") != BASELINE or checkout.comment != revision.encode("ascii")):
            raise ValueError("Runtime and recorded Git source snapshot disagree")
        root = f"VN-Upscaler-{commit_prefix}"
        policy = f"{root}/{FILE_ISOLATION_PATH}"
        if policy in checkout.namelist():
            expected_windows = windows_file_isolation_policy(checkout.read(policy))
            actual_windows = {key: manifest[key] for key in ("minimum_windows_file_isolation", "verified_windows_file_isolation")
                              if key in manifest}
            if actual_windows != expected_windows:
                raise ValueError("Runtime and source disagree on the Windows file isolation requirement")
            if minimum := actual_windows.get("minimum_windows_file_isolation"):
                package = ElementTree.fromstring(app.read("AppxManifest.xml"))
                family = package.find("{*}Dependencies/{*}TargetDeviceFamily")
                if family is None or family.get("MinVersion") != minimum:
                    raise ValueError("Package and runtime minimum Windows versions differ")
        for name, expected in runtime_guides(checkout, root).items():
            if name not in entries or app.read(name) != expected:
                raise ValueError(f"Runtime guide differs from its recorded source: {name}")
        for name in sorted(entries):
            if name == "LICENSE" or name.startswith("effects/"):
                verify_recorded_asset(checkout, root, name, app.read(name))
            if (name in PLAYER_FILES or name in BRAND_FILES) and app.read(name) != checkout.read(f"{root}/src/VnUpscaler.Player/{name}"):
                raise ValueError(f"Isolation packaging differs from the recorded source: {name}")
        if app.testzip() is not None or checkout.testzip() is not None:
            raise ValueError("A ZIP integrity check failed")
    return {"revision": revision, "runtime_sha256": runtime_hash, "source_sha256": source_hash,
            "runtime_files": len(entries), "desktop_ui": manifest.get("desktop_ui", "classic")}


def package(options):
    if options.classic_only:
        raise ValueError("The player must start through its OS-registered WinUI entry point.")
    revision, commit_time = committed_snapshot()
    require_installer_encoding(git("show", f"{revision}:src/VnUpscaler.Player/Register-Player.ps1"))
    root_name = f"VN-Upscaler-{revision[:12]}"
    source_name = root_name + "-source.zip"
    runtime_name = root_name + "-x64.zip"
    options.out.mkdir(parents=True, exist_ok=True)
    if any((options.out / name).exists() for name in (source_name, runtime_name, "SHA256SUMS.txt")):
        raise FileExistsError("Use an output folder without a package from an earlier run")

    # Only the archives and the external build logs outlive the build. A private
    # workspace also prevents two releases from sharing WinUI's generated XAML.
    with tempfile.TemporaryDirectory(prefix=f"package-{revision[:12]}-", dir=REPO / "work") as temporary:
        workspace = Path(temporary)
        candidate = workspace / "payload"
        subprocess.run([
            options.pwsh, "-NoProfile", "-File", REPO / "tools/build/Build-Dev.ps1",
            "-SkipDependencyRestore", "-DisableCompilerTracking", "-PackageWorkspace", workspace,
        ], cwd=REPO, check=True)
        subprocess.run([options.pwsh, "-NoProfile", "-File", REPO / "tools/build/Build-WinUI.ps1",
                        "-Dotnet", options.dotnet, "-Output", candidate / "ui", "-BuildWorkspace", workspace],
                       cwd=REPO, check=True)
        current_revision, _ = committed_snapshot()
        if current_revision != revision and git("diff", "--name-only", revision, current_revision, "--", *SOURCE_PATHS):
            raise ValueError("The native source revision changed while MSBuild was running")
        source_archive = git("archive", "--format=zip", f"--prefix={root_name}/", revision)
        members = runtime_files(candidate, source_archive, root_name)
        with ZipFile(io.BytesIO(source_archive)) as checkout:
            windows_isolation = windows_file_isolation_policy(checkout.read(f"{root_name}/{FILE_ISOLATION_PATH}"))
    hashes = {name: digest(data) for name, data in sorted(members.items())}
    manifest = {
        "version": 1,
        "architecture": "Windows x64",
        "runtime_isolation": "Win32 app isolation",
        "writable_volume_policy": "NTFS",
        **windows_isolation,
        "desktop_ui": "classic" if options.classic_only else "WinUI 3",
        "source_commit": revision,
        "magpie_baseline": BASELINE,
        "source_archive": source_name,
        "source_archive_sha256": digest(source_archive),
        "files": hashes,
    }
    timestamp = time.gmtime(commit_time)[:6]
    with tempfile.TemporaryDirectory(prefix=".package-", dir=options.out) as temporary:
        stage = Path(temporary)
        staged_source = stage / source_name
        staged_source.write_bytes(source_archive)
        staged_runtime = stage / runtime_name
        with ZipFile(staged_runtime, "x") as target:
            for name, data in sorted(members.items()):
                add_bytes(target, name, data, timestamp)
            add_bytes(target, "BUILD-MANIFEST.json", (json.dumps(manifest, indent=2) + "\n").encode(), timestamp)
        staged_sums = stage / "SHA256SUMS.txt"
        staged_sums.write_text(f"{digest(staged_runtime.read_bytes())}  {runtime_name}\n"
                               f"{digest(source_archive)}  {source_name}\n", encoding="ascii", newline="\n")
        verify_release(stage)
        for artifact in (staged_source, staged_runtime, staged_sums):
            print(artifact.rename(options.out / artifact.name))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    request = parser.add_mutually_exclusive_group(required=True)
    request.add_argument("--out", type=lambda raw: Path(raw).resolve(),
                         help="New local package directory on the same drive as the checkout")
    request.add_argument("--verify", type=lambda raw: Path(raw).resolve(), help="Read and verify an existing package pair")
    parser.add_argument("--pwsh", default="pwsh")
    parser.add_argument("--dotnet", default="dotnet", help="Path to the pinned .NET SDK host")
    parser.add_argument("--classic-only", action="store_true", help=argparse.SUPPRESS)
    options = parser.parse_args()
    if options.out and options.out.drive.casefold() != REPO.drive.casefold():
        parser.error("the package must stay on the checkout drive")
    try:
        if options.verify:
            print(json.dumps(verify_release(options.verify), indent=2))
        else:
            package(options)
    except (OSError, ValueError, KeyError, BadZipFile, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Package failed: {error}") from error
