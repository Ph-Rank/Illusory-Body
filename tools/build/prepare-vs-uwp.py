"""Prepare E-local UWP MSBuild inputs from the installed VS 2026 catalog, without installing them."""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path, PurePosixPath

WINDOWS_BUILD = "Microsoft.VisualStudio.Windows.Build"
VC_BASE = "Microsoft.VisualStudio.VC.MSBuild.v180.Base.UWP"
VC_X64 = "Microsoft.VisualStudio.VC.MSBuild.v180.X64.UWP"
CRT = "Microsoft.VisualCpp.CRT.Appx.Desktop.140.Msi"
VSIX_PACKAGES = (WINDOWS_BUILD, VC_BASE, VC_X64)
SIGNED_PAYLOAD_HOST = "download.visualstudio.microsoft.com"


def payload_bytes(payload, local_file):
    url = urllib.parse.urlsplit(payload["url"])
    if url.scheme != "https" or url.hostname != SIGNED_PAYLOAD_HOST:
        raise ValueError(f"unexpected payload origin {payload['url']}")
    expected = payload["sha256"].lower()
    if local_file.exists():
        data = local_file.read_bytes()
        if hashlib.sha256(data).hexdigest() == expected:
            return data
    with urllib.request.urlopen(payload["url"], timeout=45) as response:
        data = response.read()
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        raise ValueError(f"{local_file.name} sha256 {actual} does not match catalog {expected}")
    local_file.parent.mkdir(parents=True, exist_ok=True)
    local_file.write_bytes(data)
    return data


def extract_vsix(path, local_root):
    with zipfile.ZipFile(path) as package:
        for member in package.infolist():
            parts = PurePosixPath(urllib.parse.unquote(member.filename)).parts
            if tuple(p.lower() for p in parts[:2]) != ("contents", "msbuild") or member.is_dir():
                continue
            if any(p in {".", ".."} or ":" in p or "\\" in p for p in parts):
                raise ValueError(f"unsafe member name {member.filename}")
            file_path = local_root.joinpath("Contents", "MSBuild", *parts[2:])
            file_path.parent.mkdir(parents=True, exist_ok=True)
            with package.open(member) as source, file_path.open("wb") as output:
                shutil.copyfileobj(source, output)


def prepare_crt(package, local_root):
    # Extract release x64 content identified by the MSI Directory/Component/File tables.
    crt_dir = local_root / "vclibs-140"
    for payload in package["payloads"]:
        payload_bytes(payload, crt_dir / payload["fileName"])
    destination = local_root / "ExtensionSDKs" / "Microsoft.VCLibs.Desktop" / "14.0"
    appx_folder = destination / "Appx" / "Retail" / "x64"
    appx_folder.mkdir(parents=True, exist_ok=True)
    expand = Path(os.environ["SystemRoot"]) / "System32" / "expand.exe"
    cabinet = crt_dir / "cab1.cab"
    for member, folder in [
        ("SDKManifest.xml", destination),
        ("Microsoft.VCLibs.x64.14.00.Desktop.appx", appx_folder),
    ]:
        subprocess.run([str(expand), str(cabinet), "-F:" + member, str(folder)], check=True)
        if not (folder / member).is_file():
            raise ValueError(f"verified cabinet did not contain {member}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--catalog", required=True, type=Path, help="matching VS instance catalog.json")
    parser.add_argument("--vs-root", required=True, type=Path, help="installed VS 2026 build tools path")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()

    catalog = json.loads(args.catalog.read_text(encoding="utf-8-sig"))
    wanted = set(VSIX_PACKAGES + (CRT,))
    packages = {p["id"]: p for p in catalog["packages"] if p["id"] in wanted}
    if packages.keys() != wanted:
        raise ValueError(f"missing VS catalog packages: {sorted(wanted - packages.keys())}")

    build_root = args.output.resolve()
    toolset_rel = Path("Microsoft") / "VC" / "v180"
    installed_targets = args.vs_root / "MSBuild" / toolset_rel
    if not (installed_targets / "Microsoft.Cpp.targets").is_file():
        raise ValueError("cannot find installed VS 2026 VC targets")
    local_targets = build_root / "Contents" / "MSBuild" / toolset_rel
    shutil.copytree(installed_targets, local_targets, dirs_exist_ok=True)

    for name in VSIX_PACKAGES:
        package = packages[name]
        (payload,) = package["payloads"]
        local_file = build_root / f"{name}.vsix"
        payload_bytes(payload, local_file)
        extract_vsix(local_file, build_root)
    prepare_crt(packages[CRT], build_root)

    observed = [
        {"id": name, "version": packages[name]["version"], "payloads": packages[name]["payloads"]}
        for name in sorted(packages)
    ]
    (build_root / "build-payloads.json").write_text(json.dumps(observed, indent=2), encoding="utf-8")
    print(f"Prepared {build_root}")


if __name__ == "__main__":
    main()
