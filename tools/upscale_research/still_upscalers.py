"""Run pinned portable NCNN upscalers on original local PNG fixtures at 2×."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time
from zipfile import ZipFile

from PIL import Image


ROOT = Path(__file__).resolve().parents[2]
DOWNLOADS = ROOT / "work/offline-upscale-runtime"
PINNED = {
    "animevideov3": {
        "archive": "realesrgan-ncnn-vulkan-20220424-windows.zip",
        "sha256": "abc02804e17982a3be33675e4d471e91ea374e65b70167abc09e31acb412802d",
        "asset_id": 63494469,
        "prefix": "",
        "exe": "realesrgan-ncnn-vulkan.exe",
        "models": ("models/realesr-animevideov3-x2.param", "models/realesr-animevideov3-x2.bin"),
        "arguments": ("-n", "realesr-animevideov3", "-m", "models"),
        "release": "https://github.com/xinntao/Real-ESRGAN/releases/tag/v0.2.5.0",
    },
    "realcugan-se": {
        "archive": "realcugan-ncnn-vulkan-20220728-windows.zip",
        "sha256": "c6e08d46c11704b1e3a1ada9ddd591cb5005f52f132136c8633ba25def400e01",
        "asset_id": 72940024,
        "prefix": "realcugan-ncnn-vulkan-20220728-windows/",
        "exe": "realcugan-ncnn-vulkan.exe",
        "models": ("models-se/up2x-conservative.param", "models-se/up2x-conservative.bin"),
        "arguments": ("-n", "-1", "-m", "models-se"),
        "release": "https://github.com/nihui/realcugan-ncnn-vulkan/releases/tag/20220728",
    },
}


def sha256(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def stage(release, directory):
    archive = DOWNLOADS / release["archive"]
    if sha256(archive) != release["sha256"]:
        raise ValueError(f"Archive digest mismatch: {archive}")
    with ZipFile(archive) as package:
        hashes = {}
        for name in (release["exe"], "vcomp140.dll", *release["models"]):
            destination = directory / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            with package.open(release["prefix"] + name) as original, destination.open("xb") as target:
                shutil.copyfileobj(original, target)
            hashes[name] = sha256(destination)
        for member in (release["exe"], "vcomp140.dll"):
            header = (directory / member).read_bytes()
            end_of_dos_header = struct.unpack_from("<I", header, 0x3C)[0]
            if header[:2] != b"MZ" or header[end_of_dos_header:end_of_dos_header + 6] != b"PE\0\0\x64\x86":
                raise ValueError(f"Expected x64 PE in pinned ZIP: {member}")
    return hashes


def collect_inputs(items, directory):
    directory.mkdir()
    names = {}
    for item in items:
        resolved = item.resolve(strict=True)
        candidates = sorted(resolved.glob("*.png")) if resolved.is_dir() else [resolved]
        for image in candidates:
            if image.suffix.casefold() != ".png" or image.drive.casefold() != ROOT.drive.casefold():
                raise ValueError(f"Expected a local PNG fixture on the project drive: {image}")
            if not re.fullmatch(r"[A-Za-z0-9_.-]+", image.name) or image.name.casefold() in names:
                raise ValueError(f"Fixture names must be unique portable PNG names: {image.name}")
            with Image.open(image) as check:
                width, height = check.size
                if width < 32 or height < 32 or max(width, height) > 4096:
                    raise ValueError(f"Unexpected fixture geometry ({width}×{height}) in {image}")
                check.verify()
            names[image.name.casefold()] = {
                "name": image.name, "size": [width, height], "sha256": sha256(image),
            }
            shutil.copyfile(image, directory / image.name)
    if not names:
        raise ValueError("No PNG fixtures supplied")
    return list(names.values())


def process(model, root, frames, gpu):
    release = PINNED[model]
    model_root = root / model
    runtime = model_root / "runtime"
    runtime.mkdir(parents=True)
    files = stage(release, runtime)
    output = model_root / "outputs"
    output.mkdir()
    command = [str(runtime / release["exe"]), "-i", str(root / "inputs"), "-o", str(output),
               "-s", "2", "-f", "png", "-j", "1:1:1", *release["arguments"]]
    if gpu is not None:
        command.extend(("-g", str(gpu)))
    environment = dict(os.environ)
    temporary = model_root / "temporary"
    temporary.mkdir()
    environment.update(TEMP=str(temporary), TMP=str(temporary))
    begin = time.perf_counter()
    with (model_root / "inference.log").open("xb") as output_log:
        result = subprocess.run(command, cwd=runtime, stdout=output_log, stderr=subprocess.STDOUT,
                                env=environment, creationflags=0x08000000, timeout=180, check=False)
    elapsed = time.perf_counter() - begin
    if result.returncode:
        raise RuntimeError(f"{model} exited with {result.returncode}. See {output_log.name}")
    outputs = []
    for frame in frames:
        picture = output / frame["name"]
        expected = tuple(2 * dimension for dimension in frame["size"])
        with Image.open(picture) as result:
            if result.size != expected:
                raise ValueError(f"Expected 2× output from {model}: {picture}")
            result.verify()
        outputs.append({"name": picture.name, "size": expected, "sha256": sha256(picture)})
    return {"status": "pass", "release": release["release"], "asset_id": release["asset_id"],
            "archive_sha256": release["sha256"], "files": files, "requested_gpu": gpu, "frames": outputs,
            "command": command, "batch_wall_seconds": elapsed}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", action="append", required=True, type=Path, help="PNG or directory of PNG fixtures")
    parser.add_argument("--model", action="append", choices=PINNED, help="Defaults to both pinned models")
    parser.add_argument("--gpu", type=int, choices=range(16), metavar="0–15", help="NCNN device index; defaults to auto")
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    out = args.out.resolve()
    if out.drive.casefold() != ROOT.drive.casefold():
        parser.error("write all results on the same drive as the project")
    out.mkdir(parents=True, exist_ok=False)
    report = {"status": "failed", "models": {}}
    try:
        report["inputs"] = collect_inputs(args.input, out / "inputs")
        for model in dict.fromkeys(args.model or PINNED):
            try:
                report["models"][model] = process(model, out, report["inputs"], args.gpu)
            except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
                report["models"][model] = {"status": "failed", "error": str(error)}
        if all(item["status"] == "pass" for item in report["models"].values()):
            report["status"] = "pass"
    except (OSError, ValueError) as error:
        report["error"] = str(error)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(out / "result.json")
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
