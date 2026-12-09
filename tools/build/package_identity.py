"""Build the Windows external identity package for a verified VN Upscaler release."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile
from xml.etree import ElementTree
from zipfile import ZipFile

from package_native import PACKAGE_UI_ASSETS, verify_release


EXTERNAL_MANIFEST_NAMESPACE = "http://schemas.microsoft.com/appx/manifest/uap/windows10/10"
IDENTITY_NAME = "VnUpscaler.Identity.msix"
BINDING_NAME = "BUILD-MANIFEST.sha256"


def external_manifest(source):
    text = source.decode("utf-8-sig")
    if text.count("xmlns:uap11=") != 1 or text.count("</Properties>") != 1 or "xmlns:uap10=" in text:
        raise ValueError("Unexpected application manifest layout")
    text = text.replace("xmlns:uap11=", f'xmlns:uap10="{EXTERNAL_MANIFEST_NAMESPACE}"\n         xmlns:uap11=', 1)
    text = text.replace('IgnorableNamespaces="', 'IgnorableNamespaces="uap10 ', 1)
    text = text.replace("</Properties>", """  <uap10:AllowExternalContent>true</uap10:AllowExternalContent>
  </Properties>""", 1)
    ElementTree.fromstring(text)
    return text.encode("utf-8")


def build_identity(release, output, sdk_tool):
    result = verify_release(release)
    runtime = release / f"VN-Upscaler-{result['revision'][:12]}-x64.zip"
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        raise FileExistsError(output)

    with ZipFile(runtime) as package:
        manifest = external_manifest(package.read("AppxManifest.xml"))
        visuals = {name: package.read(name) for name in package.namelist()
                   if name in ("Logo.png", "resources.pri", *PACKAGE_UI_ASSETS) or
                   (name.startswith("Brand/") and name.endswith(".png"))}
        receipt = hashlib.sha256(package.read("BUILD-MANIFEST.json")).hexdigest() + "\n"

    with tempfile.TemporaryDirectory(prefix="vn-identity-", dir=output.parent) as temporary:
        stage = Path(temporary)
        (stage / "AppxManifest.xml").write_bytes(manifest)
        for name, data in visuals.items():
            asset = stage / name
            asset.parent.mkdir(parents=True, exist_ok=True)
            asset.write_bytes(data)
        (stage / BINDING_NAME).write_text(receipt, encoding="ascii")
        unsigned = stage.parent / f"{stage.name}.msix"
        try:
            # The application executable is resolved from the external NTFS location.
            subprocess.run([str(sdk_tool), "pack", "/d", str(stage), "/p", str(unsigned),
                            "/h", "SHA256", "/nv"], check=True)
            with ZipFile(unsigned) as identity:
                if (identity.read(BINDING_NAME).strip() != receipt.strip().encode("ascii") or
                        any(identity.read(name) != data for name, data in visuals.items()) or
                        identity.testzip() is not None):
                    raise ValueError("The Windows identity package failed integrity verification")
            unsigned.rename(output)
        finally:
            unsigned.unlink(missing_ok=True)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release", required=True, type=Path, help="Directory with the verified runtime and source archives")
    parser.add_argument("--output", required=True, type=Path, help=f"Path for the unsigned {IDENTITY_NAME}")
    parser.add_argument("--makeappx", default="MakeAppx.exe", help="Windows SDK MakeAppx executable")
    options = parser.parse_args()
    print(build_identity(options.release.resolve(), options.output.resolve(), options.makeappx))


if __name__ == "__main__":
    main()
