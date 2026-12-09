"""Compare the production GPU path to the original glyphs and to an unprotected CuNNy pass."""
import argparse
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import tempfile

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont


ROOT = Path(__file__).resolve().parents[2]


def pixels(image):
    return np.asarray(image.convert("RGB"), dtype=np.int16)


def make_case(folder, label, pos, lines, paper, ink, font, stripes=False):
    image = Image.new("RGB", (641, 417), paper)
    mask = Image.new("L", image.size)
    if stripes:
        pen = ImageDraw.Draw(image)
        for x in range(4, image.width, 7):
            pen.line((x, 40, x, 360), fill=ink, width=2)
    for index, line in enumerate(lines):
        target = (pos[0], pos[1] + index * 29)
        ImageDraw.Draw(image).text(target, line, font=font, fill=ink)
        ImageDraw.Draw(mask).text(target, line, font=font, fill=255)
    image.save(folder / f"{label}.png")
    return image, mask


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", type=Path, required=True)
    parser.add_argument("--effects", type=Path, required=True)
    parser.add_argument("--artwork", type=Path)
    args = parser.parse_args()
    dataset = args.artwork.resolve(strict=True) if args.artwork else None
    if dataset and (dataset / "dataset").is_dir():
        dataset /= "dataset"
    if dataset and (not list((dataset / "source").glob("*.png")) or
                    not list((dataset / "artwork").glob("*.png"))):
        parser.error("--artwork must contain populated source and artwork directories")
    work = Path(tempfile.mkdtemp(prefix="automatic-dialogue-", dir=ROOT / "work"))
    print(work, flush=True)
    (work / ".vn-effect-lab").touch()
    shutil.copytree(args.effects, work / "effects")
    lab = args.lab.resolve(strict=True)
    font = ImageFont.truetype("msyh.ttc", 20)

    def compare(label, source, size, *, preset="cunny", samples=0, before_fit=None):
        pair, timings = [], []
        for automatic in (False, True):
            out = work / f"{label}-{'auto' if automatic else 'ordinary'}.png"
            cmd = [str(lab), str(work), preset, str(source), str(out), *map(str, size), str(samples), "native"]
            if automatic or before_fit:
                cmd.append("--auto-dialogue")
            if automatic and before_fit:
                cmd.extend(["--fitted-from", *map(str, before_fit)])
            run = subprocess.run(cmd, capture_output=True, text=True, timeout=80)
            if run.returncode:
                raise RuntimeError(run.stderr or run.stdout)
            times = json.loads(run.stdout)["gpu_ms"]
            timings.append(statistics.median(times) if times else None)
            with Image.open(out) as image:
                pair.append(pixels(image))
        return pair, timings

    text = ["月光が射すころ、駅前で会いましょう。", "等最后一班车开走，我们再过马路。"]
    cases = [("light-adv", (54, 315), text, "#252536", "#f2f0e8", False),
             ("dark-nvl", (85, 52), text * 3, "#eadfc7", "#302c31", False),
             ("choices", (226, 172), ["沿着街道走", "留在这里等"], "#26333d", "#dedce6", False),
             ("single-line", (34, 92), text[:1], "#202b30", "#f1ece2", False),
             ("empty", (0, 0), [], "#26333d", "#e8edf2", False),
             ("stripes", (0, 0), [], "#252536", "#eee9df", True)]
    report = {"one_to_one": {}, "authored_2x": {}}
    passed = True
    for label, pos, lines, paper, ink, stripes in cases:
        src, mask = make_case(work, label, pos, lines, paper, ink, font, stripes)
        (plain, auto), times = compare(label, work / f"{label}.png", src.size,
                                      preset="cunny-fast" if label == "choices" else "cunny",
                                      samples=18 if label == "light-adv" else 0)
        diff = np.any(auto != plain, axis=2)
        row = {"changed_pixels": int(diff.sum())}
        if lines:
            glyph = np.asarray(mask.filter(ImageFilter.MaxFilter(3))) > 12
            errors = [float(np.abs(img - pixels(src))[glyph].mean()) for img in (plain, auto)]
            row.update(glyph_mae=errors, outside_glyph_changed=int(diff[~glyph].sum()))
            passed &= errors[1] < 0.85 * errors[0] and row["outside_glyph_changed"] < 40
        else:
            passed &= not diff.any()
        if times[0] is not None:
            row["median_gpu_ms"] = times
        report["one_to_one"][label] = row

    (plain, auto), _ = compare("fractional", work / "single-line.png", (963, 626))
    fractional_changes = int(np.any(plain != auto, axis=2).sum())
    report["fractional"] = {"output_size": [963, 626], "changed_pixels": fractional_changes}
    passed &= fractional_changes == 0

    if dataset:
        for file in sorted((dataset / "source").glob("*.png")):
            with Image.open(dataset / "reference" / file.name) as ref:
                reference, size = pixels(ref), ref.size
            with Image.open(dataset / "glyph-mask" / file.name) as truth:
                glyph = np.asarray(truth.convert("L").filter(ImageFilter.MaxFilter(3))) > 8
            (plain, auto), _ = compare(file.stem, file, size)
            errors = [float(np.abs(img - reference)[glyph].mean()) for img in (plain, auto)]
            changed = np.any(plain != auto, axis=2)
            report["authored_2x"][file.stem] = {"glyph_mae": errors, "changed_glyph_fraction": float(changed[glyph].mean()),
                "changed_elsewhere_fraction": float(changed[~glyph].mean())}
            if file.stem.endswith("_bitmap"):
                passed &= errors[1] < 0.9 * errors[0] and changed[~glyph].mean() < 0.005
            else:
                passed &= not changed.any()
        report["illustrations_without_text"] = {}
        for drawing in sorted((dataset / "artwork").glob("*.png")):
            with Image.open(drawing) as reference:
                src = reference.resize((reference.width // 2, reference.height // 2), Image.Resampling.BOX)
            case = work / f"{drawing.stem}-no-text.png"
            src.save(case)
            for scale in (1, 2):
                size = (src.width * scale, src.height * scale)
                label = f"{drawing.stem}-no-text-{scale}x"
                (plain, auto), _ = compare(label, case, size)
                difference = np.abs(plain - auto)
                affected = float(np.mean(difference.max(axis=2) >= 8))
                report["illustrations_without_text"][label] = {
                    "changed_fraction": float(np.any(difference, axis=2).mean()),
                    "changed_by_eight_or_more_fraction": affected,
                    "mean_absolute_change": float(difference.mean()),
                }
                passed &= affected < 0.01 and difference.mean() < 0.1
        # Some engines stretch the background and then redraw their text at the
        # new window DPI. The production fit path must preserve the fresh glyphs.
        original_size, fitted_size = (640, 480), (1440, 1080)
        artwork = sorted((dataset / "artwork").glob("*.png"))[0]
        with Image.open(artwork) as image:
            frame = image.convert("RGB").resize(original_size, Image.Resampling.LANCZOS).resize(fitted_size, Image.Resampling.BILINEAR)
        ImageDraw.Draw(frame).rectangle((38, 805, 1398, 1040), fill="#202832")
        mask = Image.new("L", fitted_size)
        for i, line in enumerate(text):
            where = 101, 870 + i * 44
            face = ImageFont.truetype("msyh.ttc", 29)
            ImageDraw.Draw(frame).text(where, line, fill="#e9e6e2", font=face)
            ImageDraw.Draw(mask).text(where, line, fill=255, font=face)
        source = work / "resized-game.png"
        frame.save(source)
        (full, fitted), times = compare("fit-working-image", source, fitted_size, samples=22, before_fit=original_size)
        region = np.asarray(mask.filter(ImageFilter.MaxFilter(3))) > 12
        native = pixels(frame)
        errors = [float(np.abs(image - native)[region].mean()) for image in (full, fitted)]
        report["resized_game"] = {"before_fit": original_size, "display": fitted_size, "median_gpu_ms": times,
                                  "glyph_mae": errors, "art_changes": int(np.any(fitted[:800] != native[:800], axis=2).sum())}
        passed &= errors[1] < 4 and report["resized_game"]["art_changes"] > 1000
    report["status"] = "pass" if passed else "failed"
    (work / "result.json").write_text(json.dumps(report, indent=2), "utf-8")
    print(json.dumps(report, indent=2))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
