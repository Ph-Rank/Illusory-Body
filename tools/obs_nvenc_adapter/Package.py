"""Stage the audited NVENC module and its corresponding source for portable OBS."""

import argparse
import hashlib
import json
from pathlib import Path
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile

from Audit import audit, digest, local


HERE = Path(__file__).resolve().parent


def package(module, working, evidence, output):
    if output.exists():
        raise FileExistsError(f"Choose a fresh archive name: {output}")
    receipt = module.parent / "build.json"
    build = json.loads(receipt.read_text(encoding="utf-8"))
    sources = {"obs-33.0.3-source-slice.zip": working / "source.zip", "nv-codec-headers-13.0.19.0.zip": working / "nv-codec-headers.zip"}
    scripts = ("Build.ps1", "ObsNvencAdapter.vcxproj", "obs-f2aa9ce-match-render-adapter.patch", "Audit.py", "Package.py")
    verification = {"dll_sha256": module, "diff_sha256": HERE / scripts[2], "msbuild_project_sha256": HERE / scripts[1],
                    "obs_source_archive_sha256": sources["obs-33.0.3-source-slice.zip"],
                    "nv_codec_headers_archive_sha256": sources["nv-codec-headers-13.0.19.0.zip"]}
    for field, path in verification.items():
        if build[field] != digest(path):
            raise ValueError(f"The current bytes disagree with {field}: {path}")

    reports = {}
    for log, result in evidence:
        row = audit(module, local(log), local(result))
        codec = row["codec"]
        if codec in reports:
            raise ValueError(f"Duplicate codec in the audit: {codec}")
        reports[codec] = {key: value for key, value in row.items() if key not in ("log", "report")}
    if reports.keys() != {"h264", "hevc", "av1"}:
        raise ValueError("The archive requires separate H.264, HEVC and AV1 texture-input audits")

    files = {"README.md": (HERE / "README.md").read_bytes(), "module/obs-nvenc.dll": module.read_bytes(),
             "module/build.json": receipt.read_bytes()}
    files.update({f"source/{name}": source.read_bytes() for name, source in sources.items()})
    files.update({f"source/{name}": (HERE / name).read_bytes() for name in scripts})
    files["evidence.json"] = (json.dumps(reports, indent=2, sort_keys=True) + "\n").encode("utf-8")
    sums = {path: hashlib.sha256(data).hexdigest() for path, data in files.items()}
    files["SHA256SUMS.txt"] = "".join(f"{sums[path]}  {path}\n" for path in sorted(sums)).encode("ascii")

    with tempfile.TemporaryDirectory(prefix=".nvenc-package-", dir=output.parent) as staging:
        temporary = Path(staging) / output.name
        with ZipFile(temporary, "x", compression=ZIP_DEFLATED, compresslevel=6) as archive:
            for path, data in sorted(files.items()):
                archive.writestr(path, data)
        with ZipFile(temporary) as archive:
            if set(archive.namelist()) != files.keys() or any(archive.read(path) != files[path] for path in files):
                raise ValueError("The checked archive contents differ from the staged files")
        temporary.rename(output)
    return {"members": len(files), "sha256": digest(output), "file": str(output)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", type=local, required=True)
    parser.add_argument("--work", type=local, required=True)
    parser.add_argument("--audit", nargs=2, action="append", required=True, metavar=("LOG", "RESULT"))
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    try:
        outdir = local(args.out.parent)
        print(json.dumps(package(args.module, args.work, args.audit, outdir / args.out.name), indent=2))
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
