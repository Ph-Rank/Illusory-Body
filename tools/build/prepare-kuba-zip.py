"""Prepare the pinned local Conan recipe for an independently verified kuba-zip archive."""

import argparse
import hashlib
import json
import re
import shutil
import subprocess
import tarfile
import time
from pathlib import Path, PurePosixPath

COMMIT = "9a2b1d875be5d3822b85822fbcedde49473eba34"
RECIPE_SHA256 = "0c33740aec7a3913bca07df360420c19cac5e794e0f602f14f798cb2e6f710e5"
ARCHIVE_SHA256 = "ebf489143d89761bec01353d2b3ea74b136ee5426a91a8b5bfbc0b685e49af7b"
OFFICIAL_ORIGIN = "https://github.com/kuba--/zip.git"
OFFICIAL_ARCHIVE = "https://github.com/kuba--/zip/archive/v0.3.2.tar.gz"


def read_git(repository, *args):
    return subprocess.check_output(["git", "--git-dir", str(repository), *args])


def verify_archive(repository, archive):
    origin = read_git(repository, "config", "--get", "remote.origin.url").decode().strip()
    tag = read_git(repository, "rev-parse", "refs/tags/v0.3.2^{commit}").decode().strip()
    if origin != OFFICIAL_ORIGIN or tag != COMMIT:
        raise ValueError("bare repository does not match the pinned official source tag")
    read_git(repository, "fsck", "--full", "--no-reflogs")

    tree = {}
    for entry in read_git(repository, "ls-tree", "-r", "-z", COMMIT).split(b"\0"):
        if not entry:
            continue
        header, relative_path = entry.split(b"\t", 1)
        mode, kind, object_id = header.decode().split()
        if kind != "blob" or mode not in {"100644", "100755"}:
            raise ValueError(f"unsupported git tree entry: {entry!r}")
        tree[relative_path.decode("utf-8")] = object_id, mode == "100755"

    checksum = hashlib.sha256(archive.read_bytes()).hexdigest()
    if checksum != ARCHIVE_SHA256:
        raise ValueError(f"unexpected archive digest {checksum}")

    seen = set()
    with tarfile.open(archive, "r:gz") as container:
        if container.pax_headers.get("comment") != COMMIT:
            raise ValueError("the archive git commit identity does not match")
        for member in container:
            parts = member.name.split("/")
            if parts[0] != "zip-0.3.2" or any(part in {"", ".", ".."} for part in parts):
                raise ValueError(f"unexpected tar member path: {member.name!r}")
            path = PurePosixPath(*parts[1:]).as_posix()
            if member.isdir():
                if path != "." and not any(name.startswith(path + "/") for name in tree):
                    raise ValueError(f"untracked tar directory: {path}")
                continue
            if not member.isfile() or member.issparse() or path in seen or path not in tree:
                raise ValueError(f"unrecognized tar member: {member.name!r}")
            stream = container.extractfile(member)
            if stream is None:
                raise ValueError(f"cannot read {member.name!r}")
            content = stream.read()
            git_hash = hashlib.sha1(b"blob " + str(len(content)).encode() + b"\0" + content).hexdigest()
            executable = bool(member.mode & 0o111)
            if (git_hash, executable) != tree[path]:
                raise ValueError(f"archive entry differs from official tag: {path}")
            seen.add(path)
    if seen != tree.keys():
        raise ValueError(f"archive omits tracked content: {sorted(tree.keys() - seen)}")
    return len(seen)


def prepare_recipe(upstream_recipe, destination):
    pinned_data = (upstream_recipe / "conandata.yml").read_text(encoding="utf-8")
    if pinned_data.count(RECIPE_SHA256) != 1 or OFFICIAL_ARCHIVE not in pinned_data:
        raise ValueError("expected the ConanCenter 0.3.2 recipe source metadata")
    if not re.search(r"^\s*0\.3\.2:", pinned_data, re.MULTILINE):
        raise ValueError("unexpected recipe version")
    destination.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(upstream_recipe / "conanfile.py", destination / "conanfile.py")
    (destination / "conandata.yml").write_text(
        pinned_data.replace(RECIPE_SHA256, ARCHIVE_SHA256), encoding="utf-8"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag-repo", required=True, type=Path)
    parser.add_argument("--archive", required=True, type=Path)
    parser.add_argument("--recipe", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--download-cache", required=True, type=Path)
    args = parser.parse_args()

    files = verify_archive(args.tag_repo, args.archive)
    prepare_recipe(args.recipe, args.output)

    sources = args.download_cache / "s"
    sources.mkdir(parents=True, exist_ok=True)
    cached_file = sources / ARCHIVE_SHA256
    shutil.copyfile(args.archive, cached_file)
    if hashlib.sha256(cached_file.read_bytes()).hexdigest() != ARCHIVE_SHA256:
        raise ValueError("source cache copy digest changed")
    cached_file.with_suffix(".json").write_text(
        json.dumps({"references": {"kuba-zip/0.3.2": [OFFICIAL_ARCHIVE]}, "timestamp": int(time.time())}),
        encoding="utf-8",
    )

    provenance = {
        "project": "kuba-zip/0.3.2",
        "git_origin": OFFICIAL_ORIGIN,
        "tag_commit": COMMIT,
        "archive_url": OFFICIAL_ARCHIVE,
        "conan_center_expected_sha256": RECIPE_SHA256,
        "verified_archive_sha256": ARCHIVE_SHA256,
        "verified_regular_files": files,
    }
    print(json.dumps(provenance, indent=2))


if __name__ == "__main__":
    main()
