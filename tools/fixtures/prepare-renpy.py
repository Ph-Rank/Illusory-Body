"""Extract only the official Windows Ren'Py runtime needed by the original fixture."""
from pathlib import Path
import hashlib
import shutil
import zipfile

ROOT = Path(__file__).resolve().parents[2]
SDK = ROOT / "work" / "renpy-sdk"
ARCHIVE = SDK / "renpy-8.6.2-sdk.zip"
RUNTIME = SDK / "renpy-8.6.2-windows"
EXPECTED_SHA256 = "a740bb9c3268ebf9d78ea5f121c63ea6bcdfd7bd4ff6e5b139b8a8dbc56b6e97"

if __name__ == "__main__":
    with ARCHIVE.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != EXPECTED_SHA256:
            raise SystemExit("Ren'Py archive checksum differs from the official release")
    with zipfile.ZipFile(ARCHIVE) as archive:
        for member in archive.infolist():
            prefix, _, relative = member.filename.partition("/")
            if prefix != "renpy-8.6.2-sdk" or member.is_dir():
                continue
            # This optional upstream helper attempts a per-app NVIDIA driver setting change.
            if Path(relative).name.lower() == "nvdrs.dll":
                continue
            if relative not in {"renpy.py", "LICENSE.txt"} and not relative.startswith(
                ("renpy/", "lib/python3.12/", "lib/py3-windows-x86_64/")
            ):
                continue
            output = (RUNTIME / relative).resolve()
            if not output.is_relative_to(RUNTIME.resolve()):
                raise SystemExit(f"Unsafe archive path {relative}")
            output.parent.mkdir(parents=True, exist_ok=True)
            with archive.open(member) as source, output.open("wb") as dest:
                shutil.copyfileobj(source, dest)
    print(RUNTIME)
