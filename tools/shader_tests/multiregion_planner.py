"""Compare bounded two-region CuNNy plans against the existing single GPU bounding box."""

import argparse
from dataclasses import asdict, dataclass
import json
from pathlib import Path
import random

import numpy as np
from PIL import Image

from roi_planner import (
    Plan,
    Rect,
    apply_partial_toy_pipeline,
    bicubic_affected_extent,
    ceil_div,
    full_toy_pipeline,
    plan_single_rect,
)


@dataclass(frozen=True)
class Region:
    native: Plan
    fit: Rect | None

    @property
    def groups(self) -> int:
        return self.native.groups + (self.fit.groups(16) if self.fit else 0)


@dataclass(frozen=True)
class Schedule:
    mode: str
    regions: tuple[Region, ...]
    groups: int


def union(*rects: Rect | None) -> Rect | None:
    present = [rect for rect in rects if rect is not None]
    if not present:
        return None
    return Rect(min(rect.left for rect in present), min(rect.top for rect in present),
                max(rect.right for rect in present), max(rect.bottom for rect in present))


def quadrant_bounds(changed: np.ndarray) -> tuple[Rect | None, ...]:
    """Reduce changed 16×16 tiles to four bounds, as one GPU atomic bin per tile."""
    height, width = changed.shape
    split_x, split_y = ceil_div(width, 16) // 2 * 16, ceil_div(height, 16) // 2 * 16
    quadrants = (Rect(0, 0, split_x, split_y), Rect(split_x, 0, width, split_y),
                 Rect(0, split_y, split_x, height), Rect(split_x, split_y, width, height))
    result = []
    for part in quadrants:
        rows, columns = np.nonzero(changed[part.slice])
        if not rows.size:
            result.append(None)
            continue
        source_rect = Rect(part.left + int(columns.min()), part.top + int(rows.min()),
                           part.left + int(columns.max()) + 1, part.top + int(rows.max()) + 1)
        result.append(source_rect.align(16, (width, height)))
    return tuple(result)


def schedule(
    size: tuple[int, int], fit: tuple[int, int] | None, quadrants: tuple[Rect | None, ...],
    *, split: bool, extra_region_penalty: int = 0, limit_percent: int = 60,
) -> Schedule:
    overall = union(*quadrants)
    if overall is None:
        return Schedule("unchanged", (), 0)

    native_size = (size[0] * 2, size[1] * 2)

    def make_candidate(mode: str, *bounds: Rect | None) -> Schedule:
        regions = []
        for rect in bounds:
            if rect is None:
                continue
            native = plan_single_rect(size, rect)
            footprint = (bicubic_affected_extent(native.dispatch_2x, native_size, fit)
                         .expand(1, fit).align(16, fit) if fit else None)
            regions.append(Region(native, footprint))
        return Schedule(mode, tuple(regions), sum(region.groups for region in regions))

    chosen = make_candidate("one", overall)
    if split:
        top_left, top_right, bottom_left, bottom_right = quadrants
        horiz = make_candidate("top-bottom", union(top_left, top_right),
                               union(bottom_left, bottom_right))
        vert = make_candidate("left-right", union(top_left, bottom_left),
                              union(top_right, bottom_right))
        chosen = min((chosen, horiz, vert), key=lambda candidate:
                     candidate.groups + (len(candidate.regions) - 1) * extra_region_penalty)

    full = chosen.regions[0].native.full_groups + (Rect(0, 0, *fit).groups(16) if fit else 0)
    if chosen.groups * 100 >= full * limit_percent:
        return Schedule("full", (), full)
    return chosen


def sampled_fit(native: np.ndarray, fitted: tuple[int, int], rect: Rect) -> np.ndarray:
    """A deterministic 4×4 clamp filter sharing Bicubic's geometric support."""
    height, width = native.shape

    def tap_bases(first: int, last: int, native: int, target: int) -> np.ndarray:
        return ((2 * np.arange(first, last) + 1) * native - target) // (2 * target)

    x = tap_bases(rect.left, rect.right, width, fitted[0])
    y = tap_bases(rect.top, rect.bottom, height, fitted[1])
    result = np.zeros((rect.bottom - rect.top, rect.right - rect.left), dtype=np.int32)
    for dy in range(-1, 3):
        for dx in range(-1, 3):
            xx, yy = np.clip(x + dx, 0, width - 1), np.clip(y + dy, 0, height - 1)
            result += native[yy[:, None], xx[None, :]] * (dx + 2) * (dy + 2)
    return result


def verify_temporal(cases: int) -> int:
    generator = np.random.default_rng(8421)
    geometry = random.Random(9152)
    split_count = 0
    for case in range(cases):
        width, height = geometry.randrange(97, 220), geometry.randrange(95, 197)
        size = (width, height)
        scale = geometry.choice([1.5, 3.0])
        fit = (round(width * scale), round(height * scale))
        source = generator.integers(0, 256, size=(height, width), dtype=np.int32)
        output = full_toy_pipeline(source)
        target = Rect(0, 0, *fit)
        fitted = sampled_fit(output, fit, target)
        stale = tuple(generator.integers(0, 511, size=(height, width), dtype=np.int32)
                      for _ in range(2))
        cases_in_order = (
            (Rect(0, 0, 2, 3), Rect(width - 5, height - 3, width, height)),
            (),
            (Rect(width // 2 - 4, height // 2 - 7, width // 2, height // 2 + 1),
             Rect(width // 2, height // 2 - 7, width // 2 + 7, height // 2 + 1)),
            (Rect(0, 0, width, height),),
        )
        for index, updates in enumerate(cases_in_order):
            current = source.copy()
            for rect in updates:
                current[rect.slice] ^= 217
            plan = schedule(size, fit, quadrant_bounds(current != source), split=True)
            split_count += len(plan.regions) == 2
            if plan.mode == "full":
                output = full_toy_pipeline(current)
                fitted = sampled_fit(output, fit, target)
            else:
                # All native regions must be made current before any Bicubic sampling.
                for region in plan.regions:
                    output = apply_partial_toy_pipeline(current, output, region.native, stale)
                for region in plan.regions:
                    fitted[region.fit.slice] = sampled_fit(output, fit, region.fit)
            reference = full_toy_pipeline(current)
            if (np.any(output != reference)
                    or np.any(fitted != sampled_fit(reference, fit, target))):
                raise ValueError(f"Case {case} frame {index} has stale output under {plan.mode}")
            source = current
    if split_count == 0:
        raise ValueError("Temporal proof did not exercise a split update")
    return split_count


def scenario_masks() -> dict[str, np.ndarray]:
    geometry = {
        "static": (),
        "distant symbol and dialogue": (Rect(670, 12, 690, 37), Rect(84, 493, 264, 519)),
        "distant vertical pair": (Rect(81, 20, 182, 55), Rect(92, 488, 310, 518)),
        "distant horizontal pair": (Rect(38, 493, 177, 517), Rect(697, 494, 761, 516)),
        "close across a split": (Rect(375, 491, 402, 517), Rect(412, 491, 436, 516)),
        "near diagonal pair": (Rect(200, 230, 352, 264), Rect(416, 328, 570, 354)),
        "touching dialogue and menu": (Rect(10, 258, 740, 291), Rect(680, 310, 730, 548)),
        "disjoint same quadrant": (Rect(491, 329, 501, 337), Rect(723, 553, 737, 570)),
        "dense transition": (Rect(12, 4, 785, 600),),
    }
    masks = {}
    for name, updates in geometry.items():
        changed = np.zeros((600, 800), dtype=np.bool_)
        for update in updates:
            changed[update.slice] = True
        masks[name] = changed
    return masks


def records(dataset: Path | None, limit: int, penalty: int) -> dict:
    evaluation = []

    def compare(name: str, changed: np.ndarray) -> None:
        size = (changed.shape[1], changed.shape[0])
        fit = (size[0] * 3, size[1] * 3)
        quadrants = quadrant_bounds(changed)
        one = schedule(size, fit, quadrants, split=False, limit_percent=limit)
        two = schedule(size, fit, quadrants, split=True, limit_percent=limit,
                       extra_region_penalty=penalty)
        evaluation.append({"name": name, "source": list(size), "fit": list(fit),
                           "changed_pixels": int(changed.sum()),
                           "bounds": [asdict(rect) if rect else None for rect in quadrants],
                           "single": {"mode": one.mode, "groups": one.groups},
                           "two": {"mode": two.mode, "groups": two.groups}})

    for name, changed in scenario_masks().items():
        compare(name, changed)

    if dataset:
        def load(name: str) -> np.ndarray:
            with Image.open(dataset / "source" / f"{name}.png") as image:
                return np.array(image.convert("RGB"))

        for first, second in (("adv43_partial", "adv43_complete"), ("pan00", "pan01"),
                              ("fade30", "fade75")):
            compare(f"{first} to {second}", np.any(load(first) != load(second), axis=2))
    return {"extra_region_penalty_in_group_units": penalty, "limit_percent": limit,
            "workloads": evaluation}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cases", type=int, default=50)
    parser.add_argument("--dataset", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if args.cases < 1:
        parser.error("--cases must be positive")
    proof = {"schema": 1, "scope": "CPU exact geometry and dispatch estimates. No GPU timing.",
             "temporal_sequences": args.cases, "split_updates": verify_temporal(args.cases),
             "sweep": [records(args.dataset, limit, penalty)
                       for limit in (45, 60, 75) for penalty in (0, 256, 1024)]}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")
    print(args.out)


if __name__ == "__main__":
    main()
