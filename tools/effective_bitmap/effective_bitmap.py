"""Prove exact 2-source-pixel cells can map to 3 fitted pixels inside a manual crop."""

import argparse
from dataclasses import asdict, dataclass
import hashlib
import json
from pathlib import Path

import numpy as np
from PIL import Image


@dataclass(frozen=True)
class Plan:
    source_rect: tuple[int, int, int, int]
    fitted_rect: tuple[int, int, int, int]
    source_size: tuple[int, int]
    fitted_size: tuple[int, int]

    @property
    def cells(self):
        left, top, right, bottom = self.source_rect
        return (right - left) // 2, (bottom - top) // 2


def inward_box(region, phase):
    left, top, right, bottom = region
    px, py = phase
    return left + (px - left) % 2, top + (py - top) % 2, right - (right - px) % 2, bottom - (bottom - py) % 2


def plan_geometry(source_size, fitted_size, region, crop_origin, absolute_phase):
    width, height = source_size
    left, top, right, bottom = region
    if not (0 <= left < right <= width and 0 <= top < bottom <= height):
        return None, "invalid manual rectangle"
    if 3 * width != 2 * fitted_size[0] or 3 * height != 2 * fitted_size[1]:
        return None, "fit must be exactly 3:2 on both axes"
    local_phase = tuple((a - b) % 2 for a, b in zip(absolute_phase, crop_origin, strict=True))
    snapped = inward_box(region, local_phase)
    x0, y0, x1, y1 = snapped
    if x0 >= x1 or y0 >= y1:
        return None, "no full source cells"
    if x0 % 2 or y0 % 2:
        return None, "crop-adjusted phase does not map to an integer fitted pixel"
    return Plan(snapped, tuple(3 * value // 2 for value in snapped), source_size, fitted_size), "planned"


def author_cells(rgb, box):
    left, top, right, bottom = box
    h, w = bottom - top, right - left
    if h < 2 or w < 2 or h % 2 or w % 2:
        return None, "no full source cells"
    cells = rgb[top:bottom, left:right, :3].reshape(h // 2, 2, w // 2, 2, 3)
    anchor = cells[:, 0, :, 0, :]
    if not np.all(cells == anchor[:, None, :, None, :]):
        return None, "at least one 2x cell contains unequal RGB codes"
    flat = anchor.reshape(-1, 3)
    background = flat[0]
    alternate = flat[np.any(flat != background, axis=1)]
    if not len(alternate):
        return None, "one-color rectangle has no glyph evidence"
    foreground = alternate[0]
    if np.any(alternate != foreground):
        return None, "more than two RGB codes, including AA or texture"
    if np.max(abs(foreground.astype(np.int16) - background)) < 48:
        return None, "two colors have insufficient separation"
    return anchor, "exact high-contrast two-color cells"


def calibrate_phase(rgb, region, crop_origin):
    """Find a unique phase candidate on selected pixels, without claiming author/font origin."""
    allowed = []
    for py in range(2):
        for px in range(2):
            cells, _ = author_cells(rgb, inward_box(region, (px, py)))
            if cells is not None:
                allowed.append(((px + crop_origin[0]) % 2, (py + crop_origin[1]) % 2))
    return allowed


def apply_to_fit(source, fitted, plan):
    if plan is None:
        return fitted.copy(), False, "geometry rejected"
    if source.shape[:2] != plan.source_size[::-1] or fitted.shape != (*plan.fitted_size[::-1], 4):
        raise ValueError("Plan and image geometry differ")
    cells, reason = author_cells(source, plan.source_rect)
    result = fitted.copy()
    if cells is None:
        return result, False, reason
    x0, y0, x1, y1 = plan.fitted_rect
    result[y0:y1, x0:x1, :3] = np.repeat(np.repeat(cells, 3, axis=0), 3, axis=1)
    result[y0:y1, x0:x1, 3] = 255
    return result, True, reason


def point(rgb, factor=2):
    return np.repeat(np.repeat(rgb, factor, axis=0), factor, axis=1)


def phase_shifted(source):
    return np.pad(source[:-1, :-1], ((1, 0), (1, 0), (0, 0)), mode="edge")


def move_rect(region, x, y):
    return tuple(v + offset for v, offset in zip(region, (x, y, x, y), strict=True))


def frame_seed(size, seed):
    width, height = size
    y, x = np.indices((height, width), dtype=np.uint16)
    return np.stack([(x * 7 + y * 3 + seed) & 255, (x * 2 + y * 11 + seed * 2) & 255,
                     (y * 17 + x * 3 + seed * 3) & 255, (y * 5 + x * 13 + seed * 5) & 255],
                    axis=2).astype(np.uint8)


def fixture_cases(original):
    repeated = point(original)
    h, w = repeated.shape[:2]
    roi = (89, 119, 447, 163)
    paint = (90, 120, 446, 162)
    one_off = repeated.copy()
    one_off[paint[1] + 3, paint[0] + 3, 0] ^= 1
    third_code = repeated.copy()
    third_code[paint[1] + 2:paint[1] + 4, paint[0] + 2:paint[0] + 4] = (225, 4, 93)
    partial_only = repeated.copy()
    partial_only[roi[1], roi[0], 0] ^= 1
    one_ink = repeated.copy()
    one_ink[paint[1]:paint[3], paint[0]:paint[2]] = (26, 30, 39)
    low_separation = repeated.copy()
    low_separation[paint[1]:paint[3], paint[0]:paint[2]] = 60 + (
        low_separation[paint[1]:paint[3], paint[0]:paint[2]] > 150).astype(np.uint8)
    shift = phase_shifted(repeated)
    return (
        ("clean-bitmap", repeated, roi, (0, 0), (0, 0), (w * 3 // 2, h * 3 // 2), True),
        ("partial-cell-outside", partial_only, roi, (0, 0), (0, 0), None, True),
        ("even-crop", repeated[8:-4, 2:-2], move_rect(roi, -2, -8), (2, 8), (0, 0), None, True),
        ("odd-crop-uncorrectable", repeated[1:-1, 1:-1], move_rect(roi, -1, -1), (1, 1), (0, 0), None, False),
        ("odd-global-aligned-local", shift[1:-1, 1:-1], roi, (1, 1), (1, 1), None, True),
        ("odd-preexisting-phase", shift, move_rect(roi, 1, 1), (0, 0), (1, 1), None, False),
        ("mismatch-one-pixel", one_off, roi, (0, 0), (0, 0), None, False),
        ("third-color-in-full-cell", third_code, roi, (0, 0), (0, 0), None, False),
        ("point-doubled-aa", repeated, (827, 118, 1200, 166), (0, 0), (0, 0), None, False),
        ("mixed-bitmap-and-aa", repeated, (88, 118, 1206, 166), (0, 0), (0, 0), None, False),
        ("no-content-yet", one_ink, roi, (0, 0), (0, 0), None, False),
        ("too-little-contrast", low_separation, roi, (0, 0), (0, 0), None, False),
        ("one-pixel-off-fit", repeated, roi, (0, 0), (0, 0), (w * 3 // 2 + 1, h * 3 // 2), False),
    )


def proof(work, original):
    results = []
    for index, (name, source, region, crop_origin, phase, size, expected) in enumerate(fixture_cases(original)):
        h, w = source.shape[:2]
        fit = size or (w * 3 // 2, h * 3 // 2)
        plan, note = plan_geometry((w, h), fit, region, crop_origin, phase)
        initial = frame_seed(fit, index)
        output, active, reason = apply_to_fit(source, initial, plan)
        if active != expected:
            raise AssertionError(f"{name}: expected enablement {expected}, got {active} ({note} / {reason})")
        delta = np.any(initial != output, axis=2)
        if active:
            left, top, right, bottom = plan.fitted_rect
            x0, y0, x1, y1 = plan.source_rect
            global_x, global_y = x0 + crop_origin[0] - phase[0], y0 + crop_origin[1] - phase[1]
            authored = original[global_y // 2:global_y // 2 + (y1 - y0) // 2,
                                global_x // 2:global_x // 2 + (x1 - x0) // 2]
            if not np.array_equal(output[top:bottom, left:right, :3], point(authored, 3)):
                raise AssertionError(f"{name} did not equal true authored 3x RGB")
            if np.any(output[top:bottom, left:right, 3] != 255):
                raise AssertionError("The selected opaque SDR bitmap patch needs alpha 255")
            changed = int(delta.sum())
            delta[top:bottom, left:right] = False
        else:
            changed = 0
        if np.any(delta):
            raise AssertionError(f"{name} wrote outside its validated fitted rectangle")
        results.append({"name": name, "enabled": active, "expected": expected, "source_size": [w, h], "fit": fit,
                        "source_crop_origin": crop_origin, "absolute_grid_phase": phase, "requested_roi": region,
                        "checked_phases": calibrate_phase(source, region, crop_origin),
                        "plan": asdict(plan) if plan else None, "reason": reason if plan else note,
                        "changed_fitted_pixels": changed, "outside_rgba_exact": True})
        if name == "clean-bitmap":
            rgb = Image.fromarray(source)
            baseline = np.asarray(rgb.resize(fit, Image.Resampling.BICUBIC).convert("RGBA"))
            bitmap, _, _ = apply_to_fit(source, baseline, plan)
            left, top, right, bottom = plan.fitted_rect
            fit_art = Image.fromarray(baseline).crop((left - 5, top - 5, right + 5, bottom + 5))
            fit_bitmap = Image.fromarray(bitmap).crop((left - 5, top - 5, right + 5, bottom + 5))
            proof_sheet = Image.new("RGBA", (fit_art.width, fit_art.height * 2 + 4), (34, 38, 50, 255))
            proof_sheet.paste(fit_art, (0, 0))
            proof_sheet.paste(fit_bitmap, (0, fit_art.height + 4))
            proof_sheet.save(work / "plain-fit-above-exact-grid.png")
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--showcase", required=True, type=Path, help="Clean authored source from glyph_patch_fixtures.py")
    parser.add_argument("--work", required=True, type=Path)
    args = parser.parse_args()
    with Image.open(args.showcase) as file:
        original = np.asarray(file.convert("RGB"))
    if original.shape != (360, 768, 3):
        raise ValueError("The proof uses the 768×360 original glyph showcase")
    args.work.mkdir(parents=True)
    results = proof(args.work, original)
    out = args.work / "effective-bitmap.json"
    out.write_text(json.dumps({"schema": 1, "showcase_sha256": hashlib.sha256(args.showcase.read_bytes()).hexdigest(),
                               "cases": results}, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
