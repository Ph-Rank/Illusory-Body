"""Materialize official package file aliases in the private exFAT MSYS2 tree."""

import json
from pathlib import Path, PurePosixPath
import shutil
import tarfile


WORK = Path(r"E:\VN-Upscaler\work\sunshine-windows-toolchain")
ROOT = WORK / "alternate-base" / "msys64"


def scoped(path):
    resolved = path.resolve()
    if not resolved.is_relative_to(ROOT.resolve()):
        raise ValueError("package alias points outside the private MSYS2 tree")
    return resolved


def read_aliases():
    for archive in (ROOT / "var" / "cache" / "pacman" / "pkg").glob("mingw-w64-ucrt-x86_64-*.pkg.tar.zst"):
        with tarfile.open(archive, "r:zst") as content:
            for member in content:
                if not (member.islnk() or member.issym()) or not member.name.startswith("ucrt64/"):
                    continue
                alias = scoped(ROOT / Path(PurePosixPath(member.name)))
                link = PurePosixPath(member.linkname)
                reference = ROOT / Path(PurePosixPath(*link.parts[1:])) if link.is_absolute() else (
                    ROOT / Path(link) if member.islnk() else alias.parent / Path(link)
                )
                target = scoped(reference)
                yield alias, target, archive.name


def main():
    if not (WORK / "installed-package-receipt.txt").is_file():
        raise RuntimeError("wait for the signed private pacman installation to finish")
    todo = list(read_aliases())
    copies = []
    while todo:
        deferred = []
        for alias, target, origin in todo:
            if alias.exists():
                continue
            if not target.is_file():
                deferred.append((alias, target, origin))
                continue
            alias.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(target, alias)
            copies.append((alias.relative_to(ROOT).as_posix(), target.relative_to(ROOT).as_posix(), origin))
        if len(deferred) == len(todo):
            break
        todo = deferred
    for tool in ("gcc.exe", "g++.exe", "cmake.exe", "ninja.exe", "pkgconf.exe", "windres.exe"):
        if not (ROOT / "ucrt64" / "bin" / tool).is_file():
            raise RuntimeError(f"missing signed toolchain file {tool}")
    (WORK / "materialized-aliases.json").write_text(json.dumps(copies, indent=2) + "\n", encoding="utf-8")
    print(f"Materialized {len(copies)} verified file aliases in the private E-drive toolchain")


if __name__ == "__main__":
    main()
