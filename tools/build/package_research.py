"""Archive original inputs, measured summaries and selected pictures for the VN prototype."""

import argparse
import hashlib
import json
from pathlib import Path
import stat
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile


REPO = Path(__file__).resolve().parents[2]
WORK = REPO / "work"
INVENTORY = {
    "originals/rain-platform-4x3.png": "vn-cg-assets/rain-platform-4x3.png",
    "originals/harbor-reading-room-16x9.png": "vn-cg-assets/harbor-reading-room-16x9.png",
    "originals/PROMPTS.md": "vn-cg-assets/PROMPTS.md",
    "mobile-canvas/mobile-routes.json": "mobile-upscaling/budget-v1/mobile-routes.json",
    "mobile-canvas/mobile-dialogue.png": "mobile-upscaling/budget-v1/mobile-dialogue.png",
    "dialogue-timing/dialogue-sequence.json": "dialogue-sequence/run-full-history/dialogue-sequence.json",
    "dialogue-timing/bounded-history.json": "bounded-history/run-v1/bounded-history.json",
    "nvidia-codecs/codec-dialogue.json": "nvenc-dialogue/budget-v1/codec-dialogue.json",
    "chroma/chroma-dialogue.json": "chroma-dialogue/budget-v2/chroma-dialogue.json",
    "chroma/bitmap-color-dialogue.png": "chroma-dialogue/budget-v2/hevc-bitmap-700kbps/color-dialogue.png",
    "chroma/guided-chroma.json": "guided-chroma/budget-v1/guided-chroma.json",
    "chroma/guided-color-comparison.png": "guided-chroma/budget-v1/hevc-bitmap-700kbps/guided-chroma.png",
    "equal-size/equal-size.json": "equal-size/native-v2/equal-size.json",
    "equal-size/clean.png": "equal-size/native-v2/clean.png",
    "equal-size/decoded-h264.png": "equal-size/native-v2/decoded-h264.png",
    "roi/background-prepass.json": "roi-dialogue/background-v1/background-prepass.json",
    "roi/padded-canvas.json": "roi-dialogue/padded-v1/padded-canvas.json",
}
READ_ME = """# VN Upscaler 的画质实验数据

`originals` 是本项目用于自制视觉小说样本的两张背景。复跑空间和接收端脚本时，可将原画放在 E 盘源码目录下的 `work/vn-cg-assets`。本归档不包含游戏文件或系统字体。

其余目录保留各实测的 JSON 汇总及部分对照图。JSON 中仍保留原始 E 盘记录路径和 SHA-256。编码试验以实际视频包有效负载作对照。原始编解码帧、GPU 二进制和逐轮试验仍留在 E 盘对应开发目录，源码包中保留复跑脚本及中文说明。

`MANIFEST.json` 记录本数据包每项的摘要、大小和原始位置。
"""


def add_file(archive, name, path):
    location = path.resolve(strict=True)
    if not location.is_file() or not location.is_relative_to(WORK):
        raise ValueError(f"the expected study file is outside the project: {location}")
    raw = location.read_bytes()
    archive.writestr(name, raw)
    return {"bytes": len(raw), "sha256": hashlib.sha256(raw).hexdigest(),
            "original": location.relative_to(REPO).as_posix()}


def verify(path):
    with ZipFile(path) as archive:
        manifest = json.loads(archive.read("MANIFEST.json"))
        names = archive.namelist()
        expected = set(INVENTORY) | {"README.md", "MANIFEST.json", "roi/roi-dialogue.json"}
        records = manifest["study_files"]
        if set(names) != expected or len(names) != len(expected) or set(records) != expected - {"MANIFEST.json", "README.md"}:
            raise ValueError("the evidence archive contains unexpected files")
        for name, record in records.items():
            entry = archive.getinfo(name)
            if stat.S_ISLNK(entry.external_attr >> 16) or entry.file_size != record["bytes"]:
                raise ValueError(f"the evidence member type or size changed: {name}")
            with archive.open(entry) as payload:
                if hashlib.file_digest(payload, "sha256").hexdigest() != record["sha256"]:
                    raise ValueError(f"the evidence member checksum changed: {name}")
        if archive.read("README.md") != READ_ME.encode("utf-8"):
            raise ValueError("the research archive guide differs")
    with path.open("rb") as payload:
        return {"sha256": hashlib.file_digest(payload, "sha256").hexdigest(), "study_files": len(records)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--out", type=Path)
    mode.add_argument("--verify", type=Path)
    parser.add_argument("--roi", type=Path, help="completed ROI experiment JSON under the same project")
    args = parser.parse_args()
    if args.verify:
        print(json.dumps(verify(args.verify.resolve(strict=True)), indent=2))
        return

    target = args.out.resolve()
    if args.roi is None or not target.is_relative_to(REPO / "artifacts") or target.suffix != ".zip" or target.exists():
        parser.error("supply the ROI study and a new ZIP under the project artifacts directory")
    roi = args.roi.resolve(strict=True)
    if not roi.is_relative_to(WORK) or roi.name != "roi-dialogue.json":
        parser.error("supply a completed ROI dialogue report from project work")
    roi_variants = (roi, WORK / INVENTORY["roi/background-prepass.json"], WORK / INVENTORY["roi/padded-canvas.json"])
    for trial in roi_variants:
        cases = json.loads(trial.read_text(encoding="utf-8"))["cases"]
        if len(cases) != 4 or any(len(case["variants"]) != 4 for case in cases):
            raise ValueError(f"the recorded study has missing comparison groups: {trial.name}")

    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".research-", dir=target.parent) as temporary:
        staged = Path(temporary) / target.name
        with ZipFile(staged, "x", ZIP_DEFLATED) as archive:
            provenance = {name: add_file(archive, name, WORK / source) for name, source in INVENTORY.items()}
            provenance["roi/roi-dialogue.json"] = add_file(archive, "roi/roi-dialogue.json", roi)
            archive.writestr("README.md", READ_ME)
            archive.writestr("MANIFEST.json", json.dumps({"version": 1, "study_files": provenance}, indent=2) + "\n")
        receipt = verify(staged)
        staged.rename(target)
    print(json.dumps({"file": target.name, **receipt}, indent=2))


if __name__ == "__main__":
    main()
