"""Inspect a clean, manually selected text patch and render matched-scale visual controls."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

from codec_text_study import LUMA
from effectlab import sha256


def occupied_columns(active):
    runs = np.flatnonzero(active.any(axis=0))
    return np.split(runs, np.flatnonzero(np.diff(runs) > 1) + 1) if runs.size >= 20 else []


def band_intermediate(coverage, active, chunks):
    # Long joined lines still provide independent left and right measurements.
    cells = [part for chunk in chunks for part in np.array_split(chunk, 2 if len(chunk) >= 32 else 1) if part.size]
    selected = []
    for col in cells:
        mask = active[:, col]
        if np.count_nonzero(mask) >= 16:
            selected.append(float(np.mean(coverage[:, col][mask] < .83)))
    return selected


def mask_diversity(active, chunks):
    descriptions = []
    for chunk in chunks:
        piece = active[:, chunk]
        if np.count_nonzero(piece) >= 16:
            y = np.flatnonzero(piece.any(axis=1))
            piece = piece[y[0]:y[-1] + 1]
            descriptions.append((piece.shape, np.packbits(piece).tobytes()))
    return len(set(descriptions)), len(descriptions)


def exact_repeated_grids(pixels, active):
    x_edges = active[:, 1:] | active[:, :-1]
    y_edges = active[1:, :] | active[:-1, :]
    x_changes = np.any(pixels[:, 1:] != pixels[:, :-1], axis=-1) & x_edges
    y_changes = np.any(pixels[1:, :] != pixels[:-1, :], axis=-1) & y_edges
    x_codes = np.flatnonzero(x_changes.any(axis=0))
    y_codes = np.flatnonzero(y_changes.any(axis=1))
    if x_codes.size < 5 or y_codes.size < 4:
        return []
    matches = []
    for scale in (2, 3):
        if np.unique(x_codes % scale).size == np.unique(y_codes % scale).size == 1:
            matches.append({"factor": scale, "x_boundary_mod": int((x_codes[0] + 1) % scale),
                            "y_boundary_mod": int((y_codes[0] + 1) % scale)})
    return matches


def analyze(patch):
    pixels = np.asarray(patch.convert("RGB"), dtype=np.float32)
    height, width = pixels.shape[:2]
    report = {"classification": "abstain", "size": [width, height]}
    if height < 10 or width < 25:
        report["reason"] = "crop too small"
        return report
    upper = np.median(pixels[:2], axis=0)
    lower = np.median(pixels[-2:], axis=0)
    agreement = np.max(abs(upper - lower), axis=1)
    border = np.concatenate((upper, lower), axis=0)
    spread = np.max(np.percentile(border, 90, axis=0) - np.percentile(border, 10, axis=0))
    report["border_rgb_spread"] = float(spread)
    if np.mean(agreement > 8) > .09 or spread > 24:
        report["reason"] = "background strips disagree or texture is too strong"
        return report
    vertical = np.linspace(0, 1, height, dtype=np.float32)[:, None, None]
    background = upper[None, ...] * (1 - vertical) + lower[None, ...] * vertical
    contrast_vector = pixels - background
    y = contrast_vector @ LUMA
    positives = np.count_nonzero(y >= 12)
    negatives = np.count_nonzero(y <= -12)
    if max(positives, negatives) < 45 or min(positives, negatives) > max(positives, negatives) * .08:
        report["reason"] = "insufficient single-polarity strokes"
        return report
    magnitude = y if positives > negatives else -y
    peak = float(np.percentile(magnitude[magnitude >= 12], 96))
    if peak < 42:
        report["reason"] = "foreground contrast too low"
        return report
    coverage = magnitude / peak
    active = magnitude >= max(12, .13 * peak)
    occupancy = float(np.mean(active))
    if not .012 <= occupancy <= .40:
        report["reason"] = "foreground area is too sparse or dense for a text sample"
        return report
    if np.count_nonzero(active[:2]) + np.count_nonzero(active[-2:]) > np.count_nonzero(active) * .02:
        report["reason"] = "leave a clear two-pixel background border above and below text"
        return report
    values = np.median(contrast_vector[coverage >= .94], axis=0)
    ink_y = abs(float(values @ LUMA))
    if ink_y < 12:
        report["reason"] = "ink-like samples do not share a strong color"
        return report
    distance = abs(contrast_vector - values * (magnitude / ink_y)[..., None])
    off_color = float(np.mean(np.max(distance[active], axis=1) >= max(5, .025 * peak)))
    chunks = occupied_columns(active)
    segments = band_intermediate(coverage, active, chunks)
    distinct_masks, masks = mask_diversity(active, chunks)
    intermediate = float(np.mean(coverage[active] < .83))
    levels = int(np.unique(np.rint(coverage[active] * 14)).size)
    report.update({"foreground_polarity": "light" if positives > negatives else "dark", "peak_luma_code": peak,
                   "active_samples": int(np.count_nonzero(active)), "active_fraction": occupancy,
                   "intermediate_fraction": intermediate, "intermediate_by_segment": segments,
                   "off_single_ink_fraction": off_color, "quantized_coverage_levels": levels,
                   "distinct_column_run_masks": distinct_masks, "column_run_masks": masks,
                   "exact_observed_grids": exact_repeated_grids(pixels, active)})
    if off_color > .11 or len(segments) < 3:
        report["reason"] = "multiple colors or too few independent stroke segments"
    elif intermediate <= .035 and max(segments) <= .085 and levels <= 4:
        if distinct_masks < 4 or distinct_masks < masks * .45:
            report["reason"] = "separated binary shapes offer too little diversity"
        else:
            report.update(classification="binary-like", reason="foreground is concentrated at the panel and ink levels")
    elif intermediate >= .25 and min(segments) >= .13 and levels >= 6:
        report.update(classification="smoothed-like", reason="intermediate coverage appears across independent stroke segments")
    else:
        report["reason"] = "mixed or inconclusive foreground coverage"
    return report


def load_patch(path, coords, neural_path=None):
    with Image.open(path) as file:
        frame = file.convert("RGB")
    left, top, right, bottom = coords
    if not (0 <= left < right <= frame.width and 0 <= top < bottom <= frame.height):
        raise ValueError("Rectangle is a half-open patch inside the source PNG")
    doubled = tuple(2 * edge for edge in coords)
    size = (2 * frame.width, 2 * frame.height)
    raw = frame.crop(coords)
    neighborhood = (max(0, left - 2), max(0, top - 2), min(frame.width, right + 2), min(frame.height, bottom + 2))
    support = frame.crop(neighborhood)
    patch_offset = (neighborhood[0] * 2, neighborhood[1] * 2)
    inner = tuple(value - shift for value, shift in zip(doubled, patch_offset * 2, strict=True))
    inputs = {"Raw 1x pixel grid": raw, "Nearest 2x": raw.resize((raw.width * 2, raw.height * 2), Image.Resampling.NEAREST),
              "Bicubic 2x": support.resize((support.width * 2, support.height * 2), Image.Resampling.BICUBIC).crop(inner)}
    if neural_path:
        with Image.open(neural_path) as file:
            if file.size != size:
                raise ValueError("The supplied neural output does not match exact aligned 2x source geometry")
            inputs["Supplied neural 2x"] = file.convert("RGB").crop(doubled)
    return inputs


def contact(patches, report):
    raw = patches["Raw 1x pixel grid"]
    zoom = 2 if raw.width > 220 or raw.height > 140 else 4
    width, height = raw.width * zoom, raw.height * zoom
    column_width = max(width, 260)
    result = Image.new("RGB", (2 * column_width + 32, 2 * height + 108), "#181c25")
    draw = ImageDraw.Draw(result)
    draw.text((8, 8), f"Native grid evidence: {report['classification']}", fill="#ffffff")
    draw.text((8, 25), report["reason"], fill="#c5cddd")
    draw.text((8, 42), "Raw pixel grid and 2x outputs shown at matching zoom.", fill="#c5cddd")
    for index, (label, patch) in enumerate(patches.items()):
        x = 8 + (index % 2) * (column_width + 16)
        y = 69 + (index // 2) * (height + 22)
        draw.text((x, y - 15), label, fill="#e6edf7")
        painted = patch.resize((width, height), Image.Resampling.NEAREST)
        if index == 0:
            # Render a restrained stippled raw-grid overlay without obscuring the glyphs.
            pixels = np.asarray(painted).copy()
            for axis in range(zoom, width, zoom):
                pixels[::3, axis] = (pixels[::3, axis].astype(np.uint16) * 4 + 80) // 5
            for axis in range(zoom, height, zoom):
                pixels[axis, ::3] = (pixels[axis, ::3].astype(np.uint16) * 4 + 80) // 5
            painted = Image.fromarray(pixels)
        result.paste(painted, (x, y))
    return result


def point_grid_differences(patches):
    nearest = np.asarray(patches["Nearest 2x"], dtype=np.float32)
    values = {}
    for method, image in patches.items():
        if method in ("Raw 1x pixel grid", "Nearest 2x"):
            continue
        difference = np.asarray(image, dtype=np.float32) - nearest
        values[method] = {"different_rgb_pixel_fraction": float(np.mean(np.any(difference != 0, axis=-1))),
                          "mean_absolute_luma_code_difference": float(np.mean(abs(difference @ LUMA)))}
    return values


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--rect", type=int, nargs=4, required=True, metavar=("LEFT", "TOP", "RIGHT", "BOTTOM"))
    parser.add_argument("--neural", type=Path, help="Optional matching full-size 2x texture, before aspect fit")
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    patches = load_patch(args.image, args.rect, args.neural)
    report = {"schema": 1, "native_rect": args.rect, "source_sha256": sha256(args.image),
              "supplied_neural_sha256": sha256(args.neural) if args.neural else None,
              "distance_from_2x_point_grid": point_grid_differences(patches),
              **analyze(patches["Raw 1x pixel grid"])}
    args.work.mkdir(parents=True)
    contact(patches, report).save(args.work / "glyph-patch.png")
    path = args.work / "glyph-patch.json"
    path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(path)


if __name__ == "__main__":
    main()
