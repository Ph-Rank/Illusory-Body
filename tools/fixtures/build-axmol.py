"""Build the original Axmol fixture from pinned, already-downloaded release archives."""
import argparse
import hashlib
import os
import stat
import subprocess
import tempfile
import zipfile
from pathlib import Path, PurePosixPath


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
WORK = ROOT / "work" / "axmol-sdk"
DEFAULT_CMAKE = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE"
                     r"\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe")


def stage(filename, size, sha256, expected_path):
    archive = WORK / filename
    with archive.open("rb") as file:
        digest = hashlib.file_digest(file, "sha256").hexdigest()
    if digest != sha256 or archive.stat().st_size != size:
        raise ValueError(f"unexpected Axmol release file: {archive}")
    destination = WORK / f"{archive.stem}-{digest[:8]}"
    if not destination.exists():
        staging = Path(tempfile.mkdtemp(prefix=f"{archive.stem}-", dir=WORK))
        with zipfile.ZipFile(archive) as package:
            names = set()
            for entry in package.infolist():
                path = PurePosixPath(entry.filename)
                if (path.is_absolute() or ".." in path.parts or any(":" in item or "\\" in item for item in path.parts)
                        or stat.S_ISLNK(entry.external_attr >> 16) or entry.filename.lower().rstrip("/") in names):
                    raise ValueError(f"invalid member in the pinned archive: {entry.filename}")
                names.add(entry.filename.lower().rstrip("/"))
            package.extractall(staging)
        if not (staging / expected_path).is_file():
            raise ValueError(f"pinned release is missing {expected_path}")
        staging.rename(destination)
    verified = destination / expected_path
    if not verified.is_file():
        raise ValueError(f"incomplete release extraction: {destination}")
    return verified


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cmake", type=Path, default=DEFAULT_CMAKE)
    parser.add_argument("--backend", choices=("native-gl", "angle"), default="native-gl")
    args = parser.parse_args()
    if ROOT.drive.upper() != "E:":
        parser.error("build the fixture from the E-drive project")
    cmake = args.cmake.resolve(strict=True)
    sdk = stage("axmol-2.11.5.zip", 244248389,
                "425bf1b2661b4488f1d62f24d2e7b8f0f5ce2154891820ce84c05219a5c0c0ee",
                "axmol-2.11.5/CMakeLists.txt").parent
    compiler = stage("axslcc-1.14.0-win64.zip", 5796948,
                     "5ea1ae25517a14a81b578836563837fddcb3feca005581761446f3e75986e828", "axslcc.exe")
    temp = WORK / "temp"
    temp.mkdir(exist_ok=True)
    env = dict(os.environ, AX_ROOT=str(sdk), TEMP=str(temp), TMP=str(temp))
    output = WORK / f"portable-{args.backend}"
    msbuild_properties = ("ImportDirectoryBuildProps=false", "ImportDirectoryBuildTargets=false", "TrackFileAccess=false")
    arguments = [str(cmake), "-S", str(HERE / "axmol"), "-B", str(output), "-G", "Visual Studio 18 2026", "-A", "x64",
                 f"-DAXSLCC_EXE:FILEPATH={compiler.as_posix()}",
                 f"-DAX_USE_COMPAT_GL={'ON' if args.backend == 'angle' else 'OFF'}",
                 f"-DCMAKE_VS_GLOBALS:STRING={';'.join(msbuild_properties)}",
                 "-DAX_ENABLE_MFMEDIA=OFF", "-DAX_ENABLE_MSEDGE_WEBVIEW2=OFF", "-DAX_EXT_HINT=OFF",
                 "-DAX_ENABLE_AUDIO=OFF", "-DAX_ENABLE_OPUS=OFF", "-DAX_ENABLE_3D=OFF",
                 "-DAX_ENABLE_CONSOLE=OFF", "-DAX_ENABLE_PHYSICS=OFF", "-DAX_UPDATE_BUILD_VERSION=OFF"]
    subprocess.run(arguments, cwd=WORK, env=env, check=True)
    subprocess.run([str(cmake), "--build", str(output), "--config", "Release", "--target", "VnAxmolFixture",
                    "--parallel", "3", "--", "/nr:false", *(f"/p:{prop}" for prop in msbuild_properties)],
                   cwd=WORK, env=env, check=True)
    print(output / "bin" / "VnAxmolFixture" / "Release" / "VnAxmolFixture.exe")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
