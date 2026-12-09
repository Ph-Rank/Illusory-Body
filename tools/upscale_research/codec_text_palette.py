"""Test optional RGB chroma recovery from manually configured line rectangles and ink colors."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image

from codec_text_fixtures import FIXTURES
from codec_text_study import LUMA, read_rgb, score, smoothstep, target
from effectlab import sha256


def sample_background(band):
    """Robustly estimate RGB from two three-pixel strips outside a manual text line."""
    upper = np.median(band[:3], axis=0)
    lower = np.median(band[-3:], axis=0)
    # The five-column median reduces codec spill from an occasional adjacent glyph.
    strips = np.stack((upper, lower))
    padded = np.pad(strips, ((0, 0), (2, 2), (0, 0)), mode="edge")
    width = strips.shape[1]
    return np.median([padded[:, dx:dx + width] for dx in range(5)], axis=0)


def line_samples(source, rect):
    x0, y0, x1, y1 = rect
    if x0 < 0 or y0 < 3 or x1 > source.shape[1] or y1 + 3 > source.shape[0] or x1 <= x0 or y1 <= y0:
        raise ValueError("A palette line needs valid RGB data and three available rows above and below")
    upper, lower = sample_background(source[y0 - 3:y1 + 3, x0:x1])
    height = y1 - y0
    blend = (np.arange(height, dtype=np.float32) + 1.5) / (height + 3)
    background = upper[None, ...] + (lower - upper)[None, ...] * blend[:, None, None]
    agreement = np.max(abs(lower - upper), axis=-1)
    return source[y0:y1, x0:x1], background, agreement


def correct_chroma(source, lines, *, require_color_match, code_cap=20.0):
    """Restore only expected color, from observed luma and an explicitly supplied ink RGB."""
    changed = source.copy()
    for rect, ink_code in lines:
        x0, y0, x1, y1 = rect
        region, background, agreement = line_samples(source, rect)
        ink = np.asarray(ink_code, dtype=np.float32)
        ink_delta = ink - background
        separation = ink_delta @ LUMA
        safe = np.where(abs(separation) >= 1, separation, 1)
        original_delta = region - background
        luma_from_background = original_delta @ LUMA
        alpha = np.clip(luma_from_background / safe, 0, 1)
        predicted = background + ink_delta * alpha[..., None]
        difference = predicted - region
        difference -= (difference @ LUMA)[..., None]
        ink_chroma_vector = ink_delta - separation[..., None]
        ink_chroma = np.max(abs(ink_chroma_vector), axis=-1)
        confidence = (smoothstep(24, 46, abs(separation)) * smoothstep(12, 34, ink_chroma)
                      * (1 - smoothstep(11, 28, agreement))[None, ...] * smoothstep(.12, .35, alpha))
        peak = np.max(abs(difference), axis=-1)
        if require_color_match:
            measured_chroma = original_delta - luma_from_background[..., None]
            length = np.linalg.norm(measured_chroma, axis=-1)
            ink_length = np.linalg.norm(ink_chroma_vector, axis=-1)
            cosine = np.sum(measured_chroma * ink_chroma_vector, axis=-1) / np.maximum(length * ink_length, 1e-6)
            confidence *= smoothstep(.70, .92, cosine) * smoothstep(2, 6, length) * smoothstep(2, 5, peak)
        scale = confidence * np.minimum(1, code_cap / np.maximum(peak, 1e-6))
        # Respect RGB gamut with a common scalar so channel clipping does not change luma.
        gamut_delta = np.maximum(abs(difference), 1e-6)
        gamut_margin = np.where(difference >= 0, 255 - region, region)
        gamut_scale = np.min(np.where(abs(difference) >= 1e-6, gamut_margin / gamut_delta, 1), axis=-1)
        scale = np.minimum(scale, gamut_scale)
        changed[y0:y1, x0:x1] = np.rint(region + difference * scale[..., None])
    return changed


def authored_profiles(scenes):
    """Use author line geometry and known font colors as a stand-in for manual profiles."""
    fixture_profiles = {fixture.name: fixture for fixture in FIXTURES}
    profiles = {}
    for scene in scenes:
        name = scene["name"]
        fixture = fixture_profiles[name]
        left, _, right, _ = scene["glyph_bounds_source"]
        x0, x1 = max(0, left - 3), min(scene["width"], right + 3)
        profiles[name] = [((x0, int(origin[1]) - 2, x1, int(origin[1]) + fixture.font + 3), ink)
                          for origin, ink in zip(scene["glyph_origin_source"], fixture.colors, strict=True)]
    return profiles


def evaluate(args, scenes, profiles):
    outputs = args.work / "corrected"
    cases = []
    for condition in args.conditions:
        root = args.dataset / "source" if condition == "clean" else args.codec / condition
        out = outputs / condition
        out.mkdir(parents=True)
        for scene in scenes:
            name = scene["name"]
            image = read_rgb(root / f"{name}.png")
            reference, bare, mask, _ = target(args.dataset, scene, 1)
            lines = profiles[name]
            swapped_inks = [ink for _, ink in reversed(lines)]
            wrong = [(rect, ink) for (rect, _), ink in zip(lines, swapped_inks, strict=True)]
            outside = np.ones(image.shape[:2], dtype=bool)
            for (x0, y0, x1, y1), _ in lines:
                outside[y0:y1, x0:x1] = False
            for method, proposed in (
                ("identity", image),
                ("profile", correct_chroma(image, lines, require_color_match=False)),
                ("wrong-ink", correct_chroma(image, wrong, require_color_match=False)),
                ("checked-profile", correct_chroma(image, lines, require_color_match=True)),
                ("checked-wrong-ink", correct_chroma(image, wrong, require_color_match=True)),
            ):
                difference = proposed - image
                luma_change_peak = float(np.max(abs(difference @ LUMA)))
                if luma_change_peak > .51 or np.any(difference[outside]):
                    raise AssertionError("Correction must preserve external codes and input luma within rounding")
                destination = out / f"{name}-{method}.png"
                Image.fromarray(proposed.astype(np.uint8)).save(destination)
                cases.append({"scene": name, "condition": condition, "method": method,
                              "metrics": score(proposed, reference, bare, mask),
                              "changed_pixels": int(np.count_nonzero(np.any(difference != 0, axis=-1))),
                              "peak_luma_change": luma_change_peak, "outside_line_rgb_exact": True,
                              "output_sha256": sha256(destination)})
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", required=True, type=Path)
    parser.add_argument("--codec", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--conditions", default=("clean", "chroma420", "crf23_420", "crf34_420", "crf34_444"), nargs="+")
    args = parser.parse_args()
    manifest = args.dataset / "manifest.json"
    args.work.mkdir(parents=True)
    scenes = json.loads(manifest.read_text(encoding="utf-8"))["scenes"]
    profiles = authored_profiles(scenes)
    report = {"schema": 1, "dataset_sha256": sha256(manifest), "profiles": profiles,
              "cases": evaluate(args, scenes, profiles)}
    path = args.work / "codec-text-palette.json"
    path.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(path)


if __name__ == "__main__":
    main()
