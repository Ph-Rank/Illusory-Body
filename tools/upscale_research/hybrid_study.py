# SPDX-License-Identifier: GPL-3.0-only
"""Test a cropped CuNNy dialogue region over an unchanged 2x artwork scaler."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import statistics
import subprocess

import numpy as np
from PIL import Image

from artwork_metrics import measure, reference_probes
from artwork_suite import save_contact_sheet, summarize
from compare_upscalers import luma, read_image
from effectlab import sha256


KNOWN_CUNNY = "df0f8c5d233777997d32d6dc064b88e6181c26dbf4987fd1471cf569d700fd81"
INPUTS = {
    "src/Effects/CuNNy2/CuNNy-4x16-NVL.hlsl": "effects/CuNNy2/CuNNy-4x16-NVL.hlsl",
    "src/Effects/StubDefs.hlsli": "effects/StubDefs.hlsli",
    "src/Effects/RAVU/RAVU_Lite_AR_R3.hlsl": "effects/RAVU/RAVU_Lite_AR_R3.hlsl",
    "src/Effects/RAVU/prescalers.hlsli": "effects/RAVU/prescalers.hlsli",
    "src/Effects/RAVU/ravu_lite_lut3_f16.dds": "effects/RAVU/ravu_lite_lut3_f16.dds",
    "tools/upscale_research/effects/SSimSuperRes_2x.hlsl": "effects/SSimSuperRes_2x.hlsl",
    "tools/upscale_research/HybridComposite.hlsl": "HybridComposite.hlsl",
}
LABELS = {
    "reference": "Reference",
    "base-ravu": "RAVU artwork base",
    "hybrid-ravu": "RAVU + text CuNNy",
    "base-ssim": "Fixed-chroma SSim",
    "hybrid-ssim": "SSim + text CuNNy",
    "cunny": "Full CuNNy 4x16",
}


def stage(root: Path, scratch: Path) -> dict:
    provenance = {}
    for source, destination in INPUTS.items():
        data = (root / source).read_bytes()
        if "CuNNy-4x16-NVL" in source:
            normalized = data.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
            if hashlib.sha256(normalized).hexdigest() != KNOWN_CUNNY:
                raise ValueError("The six-pixel halo requires the pinned stock CuNNy")
        target = scratch / destination
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        provenance[destination] = {"source": source, "sha256": hashlib.sha256(data).hexdigest()}
    (scratch / ".vn-hybrid-lab").touch()
    return provenance


def execute(runner: Path, scratch: Path, source: Path, output: Path, base: str,
            box: tuple[int, int, int, int], feather: int, precision: str, samples: int, halo: int = 6,
            next_frame: Path | None = None, adapter: str = "auto", storage: str = "rgba") -> dict:
    args = [str(runner), str(scratch), str(source), str(output), base, *(str(v) for v in box), str(feather),
            precision, str(samples), str(halo), adapter, storage]
    if next_frame:
        args.append(str(next_frame))
    result = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=80)
    if result.returncode:
        raise RuntimeError(f"{source.name}/{base} failed: {result.stderr.strip()}")
    return json.loads(result.stdout)


def rgba(path: Path) -> np.ndarray:
    with Image.open(path) as image:
        return np.asarray(image.convert("RGBA"))


def pixel_proof(output: Path, core: tuple[int, int, int, int], feather: int) -> dict:
    base, full, hybrid = (rgba(output / f"{name}.png") for name in ("base", "cunny", "hybrid"))
    height, width, _ = base.shape
    x = (np.arange(width) + 0.5) * 0.5
    y = (np.arange(height) + 0.5) * 0.5
    left, top, right, bottom = core
    edge = np.maximum(np.maximum(left - x, x - right)[None, :], np.maximum(top - y, y - bottom)[:, None])
    inside = edge <= 0
    outside = (edge >= feather) & ~inside
    collar = ~inside & ~outside

    def errors(expected, selected):
        difference = np.abs(hybrid[selected].astype(np.int16) - expected.astype(np.int16))
        return {"pixels": int(np.count_nonzero(selected)),
                "changed_pixels": int(np.count_nonzero(np.any(difference, axis=-1))),
                "beyond_one": int(np.count_nonzero(np.any(difference > 1, axis=-1))),
                "max_code_error": int(difference.max(initial=0))}

    t = edge[collar] / feather if feather else edge[collar]
    weight = (1 - t * t * (3 - 2 * t))[:, None]
    blend = np.rint(base[collar] * (1 - weight) + full[collar] * weight)
    return {"core_vs_full": errors(full[inside], inside), "outside_vs_base": errors(base[outside], outside),
            "feather_vs_reference": errors(blend, collar),
            "alpha_minmax": {name: [int(value[..., 3].min()), int(value[..., 3].max())]
                             for name, value in (("base", base), ("cunny", full), ("hybrid", hybrid))}}


def require_exact(proof: dict) -> None:
    if (proof["core_vs_full"]["changed_pixels"] or proof["outside_vs_base"]["changed_pixels"]
            or proof["feather_vs_reference"]["beyond_one"]):
        raise ValueError(f"Unexpected output from the cropped graph: {proof}")


def make_synthetic(target: Path) -> None:
    width, height = 73, 55
    rng = np.random.default_rng(1917)
    y, x = np.mgrid[:height, :width]
    values = rng.integers(0, 256, (height, width, 3), dtype=np.uint8)
    # Add some deterministic directional detail amid the noise.
    values[..., 1] = np.where((x + 2 * y) % 7 < 2, 252, values[..., 1])
    Image.fromarray(values).save(target)


def parity(args, runner: Path, scratch: Path, work: Path) -> list[dict]:
    source = work / "odd-edge-polychrome.png"
    make_synthetic(source)
    cases = {
        "interior": ((21, 19, 45, 34), 6, 6),
        "top-left": ((0, 0, 13, 15), 6, 6),
        "bottom-right": ((60, 43, 73, 55), 7, 6),
        "right-top": ((57, 0, 73, 8), 3, 6),
        "left-bottom": ((0, 47, 11, 55), 3, 6),
        "no-feather": ((12, 13, 52, 30), 0, 6),
        "full": ((0, 0, 73, 55), 4, 6),
        "one-pixel-core": ((29, 41, 30, 42), 2, 6),
        "short-halo-negative": ((21, 19, 45, 34), 0, 0),
    }
    results = []
    for name, (box, feather, halo) in cases.items():
        out = work / name
        run = execute(runner, scratch, source, out, args.bases[0], box, feather, args.precision, 0, halo,
                      adapter=args.adapter, storage=args.storage)
        result = pixel_proof(out, box, feather)
        if halo == 6:
            require_exact(result)
        elif not result["core_vs_full"]["changed_pixels"] or result["outside_vs_base"]["changed_pixels"]:
            raise ValueError(f"Negative control did not isolate the halo effect: {result}")
        results.append({"case": name, "halo": halo, "feather": feather, "proof": result, "execution": run})
    next_source = work / "pan-and-edit.png"
    moved = np.roll(rgba(source), (4, -7), axis=(0, 1))
    moved[20:31, 29:43, :3] = [24, 229, 180]
    Image.fromarray(moved).save(next_source)
    out = work / "alternating"
    box, feather, halo = cases["interior"]
    run = execute(runner, scratch, source, out, args.bases[0], box, feather, args.precision, 0, halo,
                  next_source, args.adapter, args.storage)
    checks = [pixel_proof(folder, box, feather) for folder in (out, out / "second", out / "first-again")]
    for proof in checks:
        require_exact(proof)
    for path in ("base.png", "cunny.png", "hybrid.png"):
        original = rgba(out / path)
        if (np.array_equal(original, rgba(out / "second" / path))
                or not np.array_equal(original, rgba(out / "first-again" / path))):
            raise ValueError(f"Alternating source did not propagate exactly through {path}")
    results.append({"case": "alternating-source-a-b-a", "halo": halo, "feather": feather,
                    "frames": checks, "execution": run})
    return results


def dialogue_box(scene: dict, margin: int) -> tuple[int, int, int, int]:
    bounds = [x["reference_glyph_bounds"] for x in scene["text"]]
    return (max(0, min(x[0] for x in bounds) // 2 - margin), max(0, min(x[1] for x in bounds) // 2 - margin),
            min(scene["width"], (max(x[2] for x in bounds) + 1) // 2 + margin),
            min(scene["height"], (max(x[3] for x in bounds) + 1) // 2 + margin))


def verify_storage(args, runner: Path, scratch: Path, work: Path) -> list[dict]:
    y, x = np.mgrid[:63, :79]
    samples = {
        "warm-cool": [(231, 52, 24, 0), (16, 197, 233, 39), (11, 26, 61, 187), (245, 223, 176, 255)],
        "violet-leaf": [(89, 23, 207, 77), (168, 221, 22, 154), (252, 33, 106, 252), (27, 95, 54, 101)],
    }
    results = []
    for label, palette in samples.items():
        source = work / f"{label}.png"
        codes = np.asarray(palette, dtype=np.uint8)[(x // 5 + y // 7 + (2 * x + y) // 11) % len(palette)]
        Image.fromarray(codes).save(source)
        box, feather = ((0, 21, 32, 45), 6) if label == "warm-cool" else ((31, 16, 73, 46), 7)
        for base in args.bases:
            checks = {}
            for format_name, dxgi_code in (("rgba", 28), ("bgra", 87)):
                out = work / label / base / format_name
                run = execute(runner, scratch, source, out, base, box, feather, args.precision, 0,
                              adapter=args.adapter, storage=format_name)
                if run["storage_format"] != dxgi_code:
                    raise ValueError("Actual DXGI source format differs from requested storage")
                proof = pixel_proof(out, box, feather)
                require_exact(proof)
                if any(limits != [255, 255] for limits in proof["alpha_minmax"].values()):
                    raise ValueError("Shader failed to preserve the expected opaque output convention")
                checks[format_name] = {"proof": proof, "execution": run}
            for path in ("base.png", "cunny.png", "hybrid.png"):
                a, b = (rgba(work / label / base / fmt / path) for fmt in ("rgba", "bgra"))
                if not np.array_equal(a, b):
                    raise ValueError(f"RGBA and BGRA sampling disagree for {label}/{base}/{path}")
            results.append({"fixture": label, "source_sha256": sha256(source),
                            "source_alpha_values": np.unique(codes[..., 3]).tolist(), "base": base,
                            "rgba_vs_bgra_all_rgba_codes": True, "storage": checks})
    return results


def timing_summary(run: dict) -> dict:
    def stats(values):
        if len(values) < run["requested_samples"]:
            raise RuntimeError("A path lost a timestamp sample")
        return {"count": len(values), "median_ms": statistics.median(values),
                "p90_ms": float(np.quantile(values, 0.9)), "min_ms": min(values), "max_ms": max(values)}

    return {k: stats(v) for k, v in run["gpu_ms"].items()}


def matrix(args, runner: Path, scratch: Path, work: Path) -> dict:
    dataset = args.dataset.resolve(strict=True)
    manifest = dataset / "manifest.json"
    scenes = [entry for entry in json.loads(manifest.read_text(encoding="utf-8"))["scenes"]
              if entry["font_variant"] == "aa"]
    inputs = {"clean": dataset / "source"}
    if args.decoded:
        inputs["crf34"] = args.decoded.resolve(strict=True)
    all_results, cases = [], []
    contact = {kind: [] for kind in inputs}
    adapter = None
    for scene in scenes:
        key = scene["name"]
        expected = scene["width"] * 2, scene["height"] * 2
        reference_path = dataset / "reference" / f"{key}.png"
        reference = read_image(reference_path, expected)
        mask = dataset / "glyph-mask" / f"{key}.png"
        with Image.open(mask) as glyph:
            probes = reference_probes(luma(reference), scene["panel_y_reference_px"], glyph)
        core = dialogue_box(scene, args.margin)
        for kind, folder in inputs.items():
            source = folder / f"{key}.png"
            images = {"reference": reference}
            for base in args.bases:
                out = work / "renders" / kind / key / base
                run = execute(runner, scratch, source, out, base, core, args.feather, args.precision, args.samples,
                              adapter=args.adapter, storage=args.storage)
                device = (run["adapter_vendor"], run["adapter_device"], run["no_fp16"])
                if adapter is not None and device != adapter:
                    raise ValueError("GPU or precision changed during the matrix")
                adapter = device
                proof = pixel_proof(out, core, args.feather)
                require_exact(proof)
                crop = run["crop"]
                cases.append({"input": kind, "scene": key, "base": base, "input_sha256": sha256(source),
                              "execution": run, "proof": proof,
                              "source_crop_share": ((crop[2] - crop[0]) * (crop[3] - crop[1])
                                                    / (scene["width"] * scene["height"])),
                              "timing": timing_summary(run) if args.samples else None})
                for path, model in (("base", f"base-{base}"), ("cunny", "cunny"), ("hybrid", f"hybrid-{base}")):
                    rendered = out / f"{path}.png"
                    image = read_image(rendered, expected)
                    if model in images:
                        if not np.array_equal(np.asarray(images[model]), np.asarray(image)):
                            raise ValueError("Stock CuNNy changed with the choice of base")
                        continue
                    images[model] = image
                    all_results.append({"input": kind, "scene": key, "model": model, "font_variant": "aa",
                                        "output_sha256": sha256(rendered), "metrics": measure(luma(image), probes)})
            for label, area in (("artwork texture", probes.artwork_crop), ("CJK text", probes.text_crop)):
                display_name = scene["sequence"].replace("_", " ")
                contact[kind].append((f"{display_name} | {label}", {k: im.crop(area) for k, im in images.items()}))
    for kind, rows in contact.items():
        names = {k: label for k, label in LABELS.items() if k in rows[0][1]}
        save_contact_sheet(work / f"contact-{kind}.png", f"2x cropped CuNNy for CJK dialogue | {kind}", rows, names)
    return {"dataset_manifest_sha256": sha256(manifest), "adapter": adapter, "cases": cases,
            "results": all_results, "summary": summarize(all_results)}


def sweep(args, runner: Path, scratch: Path, work: Path) -> list[dict]:
    dataset = args.dataset.resolve(strict=True)
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    scene = next(item for item in manifest["scenes"] if item["font_variant"] == "aa")
    width, height = scene["width"], scene["height"]
    source = dataset / "source" / f"{scene['name']}.png"
    tight = dialogue_box(scene, args.margin)
    cases = {"tight-glyphs": tight, "full-dialogue-line": (0, tight[1], width, tight[3]),
             "quarter": (width // 4, height // 4, 3 * width // 4, 3 * height // 4),
             "half": (0, height // 4, width, 3 * height // 4),
             "near-full": (width // 20, height // 20, width - width // 20, height - height // 20),
             "full": (0, 0, width, height)}
    results = []
    for label, box in cases.items():
        for base in args.bases:
            out = work / "renders" / label / base
            run = execute(runner, scratch, source, out, base, box, args.feather, args.precision, args.samples,
                          adapter=args.adapter, storage=args.storage)
            proof = pixel_proof(out, box, args.feather)
            require_exact(proof)
            left, top, right, bottom = run["crop"]
            crop_pixels = (right - left) * (bottom - top)
            left, top, right, bottom = run["support"]
            paint_source_pixels = (right - left) * (bottom - top)
            # Source copy plus eight RGBA8 feature planes and one 2x RGBA8 output.
            # The separate base patch covers only the painted 2x support.
            storage_bytes = 52 * crop_pixels + 16 * paint_source_pixels
            results.append({"load": label, "source_sha256": sha256(source), "base": base,
                            "crop_share": crop_pixels / (width * height), "sidecar_texel_bytes": storage_bytes,
                            "execution": run, "proof": proof, "timing": timing_summary(run) if args.samples else None})
    return results


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("parity", "matrix", "storage", "sweep"), required=True)
    for name in ("--runner", "--work"):
        parser.add_argument(name, type=Path, required=True)
    for name in ("--dataset", "--decoded"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--bases", choices=("ravu", "ssim"), nargs="+", default=("ravu", "ssim"))
    parser.add_argument("--feather", type=int, choices=range(65), default=6, metavar="0–64")
    parser.add_argument("--margin", type=int, choices=range(33), default=3, metavar="0–32")
    parser.add_argument("--samples", type=int, choices=range(101), default=0, metavar="0–100")
    parser.add_argument("--precision", choices=("native", "fp32"), default="native")
    parser.add_argument("--adapter", choices=("auto", "intel", "nvidia", "warp"), default="auto")
    parser.add_argument("--storage", choices=("rgba", "bgra"), default="rgba")
    args = parser.parse_args()
    if args.mode in ("matrix", "sweep") and not args.dataset:
        parser.error(f"{args.mode} mode requires --dataset")
    work = args.work.resolve()
    work.mkdir(parents=True)
    runner = Path(shutil.copy2(args.runner.resolve(strict=True), work / "HybridLab.exe"))
    scratch = work / "compiler"
    research = stage(root, scratch)
    report = {"schema": 1, "mode": args.mode, "precision": args.precision, "runner_sha256": sha256(runner),
              "sources": research, "normalized_stock_cunny_sha256": KNOWN_CUNNY,
              "feather_source_px": args.feather, "dialogue_margin_source_px": args.margin,
              "requested_adapter": args.adapter, "requested_storage": "paired" if args.mode == "storage" else args.storage}
    if args.mode == "parity":
        report["cases"] = parity(args, runner, scratch, work)
    elif args.mode == "matrix":
        report.update(matrix(args, runner, scratch, work))
    elif args.mode == "storage":
        report["cases"] = verify_storage(args, runner, scratch, work)
    else:
        report["cases"] = sweep(args, runner, scratch, work)
    path = work / "hybrid-study.json"
    path.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(path)


if __name__ == "__main__":
    main()
