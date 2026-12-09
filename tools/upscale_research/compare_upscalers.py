"""Compare standalone Magpie shaders on a new, isolated VN fixture matrix."""

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "visual_bench"))
from benchmark import comparison_sheet, luma, read_image, score_region, write_json

from effectlab import render, sha256, stage_effect


SCENES = ("adv43_complete", "adv43_choice", "nvl_page", "pan01", "fade75", "bitmap43_complete")
CAPTURED_IN_CODEC_CASE = SCENES[:-1]
DEFAULT_CANDIDATES = ("bilinear", "cunny-4x16", "anime4k-small", "ravu-lite-ar-r3", "artcnn-c4f16",
                      "artcnn-c4f32", "artcnn-c4f16-ds")


def candidate_paths(root: Path, generated: Path) -> dict:
    effects = root / "src/Effects"
    ravu = effects / "RAVU"
    return {
        "bilinear": (effects / "Bilinear.hlsl", ()),
        "cunny-4x16": (effects / "CuNNy2/CuNNy-4x16-NVL.hlsl", ()),
        "anime4k-small": (effects / "Anime4K/Anime4K_Upscale_S.hlsl", ()),
        "ravu-lite-ar-r3": (ravu / "RAVU_Lite_AR_R3.hlsl",
                            (ravu / "prescalers.hlsli", ravu / "ravu_lite_lut3_f16.dds")),
        "artcnn-c4f16": (root / "src/Effects/VisualNovel/ArtCNN_C4F16.hlsl", ()),
        "artcnn-c4f32": (generated / "ArtCNN_C4F32.hlsl", ()),
        "artcnn-c4f16-ds": (generated / "ArtCNN_C4F16_DS.hlsl", ()),
        "fsr-easu": (effects / "FSR/FSR_EASU.hlsl", ()),
        "nis": (effects / "NIS/NIS.hlsl", tuple(effects / "NIS" / name for name in (
            "NIS_Scaler.hlsli", "Coef_USM.dds", "Coef_Scale.dds"))),
        "cas-scaling": (effects / "CAS/CAS_Scaling.hlsl", ()),
    }


def codec_sources(report: Path, dataset: Path) -> tuple[dict[str, Path], dict]:
    data = json.loads(report.read_text(encoding="utf-8"))
    old_dataset = Path(data["dataset"])
    directory = report.parent / "crf-34/decoded"
    signed = {name: frame["sha256"] for video in data["qualities"]["34"]["videos"]
              for name, frame in video["frames"].items()}
    decoded = {}
    for name in CAPTURED_IN_CODEC_CASE:
        key = f"{name}.png"
        path = directory / key
        if sha256(path) != signed[name]:
            raise ValueError(f"Encoded input identity changed for {name}")
        for stage in ("source", "reference"):
            if sha256(dataset / stage / key) != sha256(old_dataset / stage / key):
                raise ValueError(f"Encoded and clean benchmarks use different original fixtures for {name}")
        decoded[name] = path
    return decoded, {"report": str(report), "report_sha256": sha256(report),
                     "color": data["video_color"], "crf": 34}


def scores(image, reference, scene: dict) -> dict:
    actual = luma(image)
    expected = luma(reference)
    regions = {"whole": (0, 0, 1, 1), "artwork": scene["artwork_probe"], "text": scene["text_probe"]}
    result = {name: score_region(actual, expected, rect) for name, rect in regions.items()}
    rgb_error = np.abs(np.asarray(image, dtype=np.int16) - np.asarray(reference, dtype=np.int16))
    result["whole"]["rgb_mae"] = float(np.mean(rgb_error))
    return result


def summary(results: list[dict]) -> list[dict]:
    result = []
    for kind in sorted({row["input"] for row in results}):
        for model in sorted({row["candidate"] for row in results}):
            calls = [row for row in results if row["input"] == kind and row["candidate"] == model]
            antialias = [row for row in calls if not row["bitmap_font"]]
            result.append({"input": kind, "candidate": model, "scenes": len(calls),
                "artwork_luma_psnr_mean": statistics.mean(row["scores"]["artwork"]["luma_psnr_db"] for row in calls),
                "antialias_text_luma_psnr_mean": statistics.mean(
                    row["scores"]["text"]["luma_psnr_db"] for row in antialias),
                "antialias_text_gradient_mae_mean": statistics.mean(
                    row["scores"]["text"]["gradient_mae"] for row in antialias),
                "mean_rgb_mae": statistics.mean(row["scores"]["whole"]["rgb_mae"] for row in calls)})
    return result


def compare(args, root: Path) -> None:
    work = args.work.resolve()
    work.mkdir(parents=True)
    dataset = args.dataset.resolve()
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    scenes = {scene["name"]: scene for scene in manifest["scenes"] if scene["name"] in SCENES}
    if scenes.keys() != set(SCENES):
        raise ValueError("The complete set of validation scenes is required")
    compiled = {}
    candidates = candidate_paths(root, args.generated.resolve())
    for label in args.candidates or DEFAULT_CANDIDATES:
        shader, companions = candidates[label]
        compiled[label] = stage_effect(work / "compilers" / label, shader, root / "src/Effects", companions)

    sources = {"clean": {name: dataset / "source" / f"{name}.png" for name in SCENES}}
    encoded_meta = None
    if args.encoded_report:
        sources["crf34"], encoded_meta = codec_sources(args.encoded_report.resolve(), dataset)
    runner = args.runner.resolve()
    adapter = None
    results = []
    for kind, files in sources.items():
        for name, input_path in files.items():
            scene = scenes[name]
            size = (scene["width"] * 2, scene["height"] * 2)
            truth = dataset / "reference" / f"{name}.png"
            reference = read_image(truth, size)
            outputs = {}
            for label in compiled:
                target = work / "renders" / kind / label / f"{name}.png"
                target.parent.mkdir(parents=True, exist_ok=True)
                execution = render(runner, work / "compilers" / label, input_path, target, size, args.precision)
                current = (execution["adapter_vendor"], execution["adapter_device"])
                if adapter is None:
                    adapter = current
                if current != adapter:
                    raise RuntimeError("EffectLab switched adapters between candidates")
                image = read_image(target, size)
                outputs[label] = image
                results.append({"input": kind, "scene": name, "candidate": label, "size": size,
                    "bitmap_font": scene["bitmap_text"], "input_sha256": sha256(input_path),
                    "reference_sha256": sha256(truth), "output_sha256": sha256(target),
                    "execution": execution, "scores": scores(image, reference, scene)})
            if name in {"adv43_complete", "nvl_page"}:
                comparison_sheet(outputs, reference, scene["text_probe"], work / f"{kind}-{name}.png")
    write_json(work / "upscale-candidates.json", {
        "schema": 1, "model_scope": "One standalone Magpie effect per candidate, no presentation or capture.",
        "precision": args.precision, "runner_sha256": sha256(runner), "encoded": encoded_meta,
        "adapter": adapter, "effects": compiled, "results": results, "summary": summary(results),
    })
    print(work / "upscale-candidates.json")


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "dataset", "generated", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--encoded-report", type=Path)
    parser.add_argument("--candidates", nargs="+", choices=tuple(candidate_paths(root, root)))
    parser.add_argument("--precision", choices=("native", "fp32"), default="native")
    args = parser.parse_args()
    try:
        compare(args, root)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
