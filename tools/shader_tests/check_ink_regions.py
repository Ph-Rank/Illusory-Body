"""Compare complete production frames with the GPU's incremental artwork and text passes."""
import argparse
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import tempfile

import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageOps

from study_vertical_text import ROOT, background, font_pair


CASES = {
    "fractional": ((639, 407), (1013, 645)),
    "native": ((639, 407), (639, 407)),
    "integer": ((641, 417), (1282, 834)),
    "stride-two": ((321, 2161), (483, 3252)),
}


def scenes(folder, size):
    width, height = size
    _, japanese = font_pair(None, None)
    stride = max(1, (height + 720) // 1440)
    face = ImageFont.truetype(str(japanese), 20 * stride)
    ruby = ImageFont.truetype(str(japanese), 10 * stride)
    base = ImageOps.fit(background(1, False).convert("RGB"), size)
    pen = ImageDraw.Draw(base)
    pen.rectangle((0, 0, width * 4 // 5, height * 4 // 5), fill="#35354a")
    pen.rectangle((width // 4, height * 4 // 5, width - 1, height - 1), fill="#d4dfd3")
    labels = []

    def save(label, frame):
        frame.save(folder / f"{len(labels):02d}-{label}.png", compress_level=2)
        labels.append(label)

    def draw_ink(frame, at, text, font, color):
        mask = Image.new("L", size)
        ImageDraw.Draw(mask).text(at, text, fill=255, anchor="lt", font=font)
        frame.paste(color, (0, 0), mask.point(lambda v: 255 if v >= 104 else 0))

    save("open", base)
    save("unchanged", base)
    page = base.copy()
    # Put strokes and their newly appearing neighbors on both sides of a 32-sample tile.
    for i, line in enumerate(("灯台の", "灯台の明かり", "灯台の明かりが海面に映る")):
        page = base.copy()
        draw_ink(page, (27 * stride, 29 * stride), line, face, "#fff2d4")
        save(f"reveal-{i}", page)
    vertical = page.copy()
    x, y = width // 2, height // 3
    for i, char in enumerate("港に帰る時が来た"):
        draw_ink(vertical, (x, y + i * 21 * stride), char, face, "#fff1dc")
    save("vertical", vertical)
    annotated = vertical.copy()
    for i, char in enumerate("みなと"):
        draw_ink(annotated, (x + 22 * stride, y + i * 10 * stride), char, ruby, "#ffe2ad")
    save("ruby", annotated)
    command = annotated.copy()
    draw_ink(command, (width // 3 + 9, height * 4 // 5 + 13), "装備  指令  防御", face, "#253145")
    save("command", command)
    save("command-dismissed", annotated)
    save("ruby-erased", vertical)
    save("vertical-erased", page)
    corner = page.copy()
    corner.putpixel((width - 1, height - 1), (241, 33, 155))
    save("last-texel", corner)
    opposite = corner.copy()
    opposite.putpixel((0, 0), (2, 177, 33))
    save("first-texel", opposite)
    separated = opposite.copy()
    separated.putpixel((5, height // 2), (5, 234, 111))
    separated.putpixel((width - 4, height // 2), (227, 73, 201))
    save("two-edges", separated)
    def changed_at(previous, label, points):
        image = previous.copy()
        for point in points:
            r, g, b = image.getpixel(point)
            image.putpixel(point, (r ^ 199, g ^ 113, b ^ 242))
        save(label, image)
        return image
    diagonal = changed_at(separated, "diagonal", [(9, height - 12), (width - 11, 10)])
    four = changed_at(diagonal, "four-corners", [(9, 14), (width - 9, 14), (10, height - 12), (width - 11, height - 12)])
    same = changed_at(four, "same-quadrant", [(width // 12, height // 6), (width // 3, height // 3)])
    center = changed_at(same, "meeting-at-center", [(width // 2 + dx, height // 2 + dy)
                        for dx, dy in ((-11, -11), (-11, 12), (12, -11), (12, 12))])
    overlap = changed_at(center, "overlapping-halos", [(width // 2 - 12, height // 7),
                         (width // 2 + 12, height // 7 + 1), (width // 2 - 12, height // 7 + 20),
                         (18, height - 13), (width - 17, height - 8)])
    probes = [((2 * x + 1) * width // 16, (2 * y + 1) * height // 16)
              for y in range(8) for x in range(8)]
    # Preserve every quick sample in an otherwise entirely different scene.
    # Only a complete comparison can discover these pixels.
    unsampled = ImageOps.invert(overlap)
    for point in probes:
        unsampled.putpixel(point, overlap.getpixel(point))
    save("unchanged-probes", unsampled)
    changed_at(unsampled, "changed-probes", probes)
    save("erased-page", base)
    save("fade", Image.blend(base, Image.new("RGB", size, "#0b1014"), 0.68))
    save("black", Image.new("RGB", size))
    save("black-held", Image.new("RGB", size))
    # The selected command has nearly the same luminance as the background.
    # No other text is present, so an ordinary-vs-adaptive difference on this
    # frame can only come from the colored strokes being exercised.
    palette = Image.new("RGB", size, (25, 116, 125))
    save("command-paper", palette)
    selected = palette.copy()
    command_at = (19 * stride, 25 * stride)
    draw_ink(selected, command_at, "艦隊指令 移動", face, (237, 60, 28))
    save("colored-label", selected)
    save("colored-held", selected)
    faded = selected.copy()
    faded.paste((110, 91, 95), (32 * stride, 28 * stride, 39 * stride, 34 * stride))
    save("third-color", faded)
    save("colored-reselected", selected)
    save("command-cleared", palette)
    save("next-scene", annotated)
    return labels


def run(args, work, case):
    size, output = CASES[case]
    folder = work / case
    inputs = folder / "inputs"
    inputs.mkdir(parents=True)
    labels = scenes(inputs, size)
    results = {}
    modes = [("full", args.lab), ("regions", args.lab)]
    if args.baseline_lab:
        modes.append(("baseline", args.baseline_lab))
    selection = ["--adapter", args.adapter] if args.adapter != "auto" else []
    for mode, lab in modes:
        command = [str(lab), *(selection if mode != "baseline" else []), str(work), "cunny", str(inputs), str(folder / mode),
                   *map(str, output), "0", args.precision, "--sequence-full" if mode == "full" else "--sequence-regions"]
        result = subprocess.run(command, capture_output=True, text=True, timeout=70)
        (folder / f"{mode}.log").write_text(result.stdout + result.stderr, encoding="utf-8")
        result.check_returncode()
        results[mode] = json.loads(result.stdout)
        if (results[mode]["adapter_vendor"], results[mode]["adapter_device"]) != (
                results["full"]["adapter_vendor"], results["full"]["adapter_device"]):
            raise RuntimeError("Compared runs used different DXGI adapters")
    records = []
    for i, path in enumerate(sorted((folder / "full").glob("*.png"))):
        with Image.open(path) as first, Image.open(folder / "regions" / path.name) as second:
            a, b = np.asarray(first.convert("RGBA")), np.asarray(second.convert("RGBA"))
        delta = np.any(a != b, axis=-1)
        region = results["regions"]["frames"][i]
        groups = [x * y * z for x, y, z in region["groups"]]
        record = {"frame": labels[i], "different_pixels": int(delta.sum()), "groups": groups,
                  "full_gpu_ms": results["full"]["frames"][i]["gpu_ms"], "regional_gpu_ms": region["gpu_ms"]}
        if "compared_tiles" in region:
            record["compared_tiles"] = region["compared_tiles"]
        if "baseline" in results:
            previous = results["baseline"]["frames"][i]
            record["baseline_groups"] = [x * y * z for x, y, z in previous["groups"]]
            record["baseline_gpu_ms"] = previous["gpu_ms"]
        if delta.any():
            y, x = np.where(delta)
            record["difference_bounds"] = [int(x.min()), int(y.min()), int(x.max() + 1), int(y.max() + 1)]
        records.append(record)
    if len(records) != len(labels):
        raise RuntimeError("The lab did not export every complete frame")
    repeat = all(not any(row["groups"]) for row in records if row["frame"] in ("unchanged", "black-held", "colored-held"))
    full_composite = records[0]["groups"][9]
    sparse = [row for row in records if row["frame"] in ("reveal-1", "ruby", "last-texel", "first-texel")]
    localized = all(0 < row["groups"][9] < full_composite for row in sparse)
    by_name = {row["frame"]: row for row in records}
    exact_grid = [(n + 15) // 16 for n in size]
    scan = all(by_name[label].get("compared_tiles") == exact_grid
               for label in ("unchanged", "two-edges", "diagonal", "unchanged-probes"))
    dense = all(by_name[label].get("compared_tiles") == [0, 0] for label in ("fade", "changed-probes"))
    split = all(0 < by_name[label]["groups"][9] < full_composite * 0.55 for label in ("diagonal", "four-corners"))
    # Ensure the two independent positive controls reached the actual GPU branch.
    def active_pixels(label):
        filename = f"{labels.index(label):02d}-{label}.png"
        raw = folder / f"ordinary-{label}.png"
        probe = subprocess.run([str(args.lab), *selection, str(work), "cunny", str(inputs / filename),
                                str(raw), *map(str, output), "0", args.precision],
                               capture_output=True, timeout=20, check=True)
        identity = json.loads(probe.stdout)
        if any(identity[key] != results["full"][key] for key in ("adapter_vendor", "adapter_device", "no_fp16")):
            raise RuntimeError("Ordinary rendering used a different device or precision")
        with Image.open(raw) as ordinary, Image.open(folder / "full" / filename) as corrected:
            return int(np.any(np.asarray(ordinary.convert("RGB")) != np.asarray(corrected.convert("RGB")), axis=-1).sum())

    ink_pixels = active_pixels("ruby")
    colored_pixels = active_pixels("colored-label")
    timings = {}
    for mode in ("full", "regional"):
        samples = [row[f"{mode}_gpu_ms"] for row in sparse if row[f"{mode}_gpu_ms"] is not None]
        timings[mode] = statistics.median(samples) if samples else None
    return {"pass": repeat and localized and split and scan and dense and ink_pixels > 0 and colored_pixels > 0 and not any(row["different_pixels"] for row in records),
            "source": size, "output": output, "adapter_vendor": results["full"]["adapter_vendor"],
            "adapter_device": results["full"]["adapter_device"], "precision": args.precision, "active_ink_pixels": ink_pixels,
            "active_colored_ink_pixels": colored_pixels,
            "duplicates_skipped": repeat, "small_updates_localized": localized,
            "separated_updates_localized": split, "exact_scan_preserved": scan, "dense_scan_skipped": dense,
            "sparse_median_gpu_ms": timings, "frames": records}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", type=lambda p: Path(p).resolve(strict=True), required=True)
    parser.add_argument("--effects", type=lambda p: Path(p).resolve(strict=True), required=True)
    parser.add_argument("--baseline-lab", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--precision", choices=("native", "fp32"), default="native")
    parser.add_argument("--adapter", choices=("auto", "intel", "nvidia", "amd", "warp"), default="auto")
    parser.add_argument("--case", choices=CASES, action="append", required=True)
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="ink-regions-", dir=ROOT / "work"))
    print(work, flush=True)
    (work / ".vn-effect-lab").touch()
    shutil.copytree(args.effects, work / "effects")
    report = {}
    for case in args.case:
        report[case] = run(args, work, case)
        (work / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(case, "PASS" if report[case]["pass"] else "FAIL", flush=True)
    raise SystemExit(int(not all(row["pass"] for row in report.values())))
