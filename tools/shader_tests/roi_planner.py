"""Plan and verify spatial tile updates for the CuNNy 4x16 NVL pass graph."""

import argparse
from dataclasses import asdict, dataclass
import itertools
import json
from pathlib import Path
import random

import numpy as np

FIRST_FIVE_TILE = 8
OUTPUT_TILE = 16
LAYERS = 6


@dataclass(frozen=True)
class Rect:
    left: int
    top: int
    right: int
    bottom: int

    @property
    def area(self) -> int:
        return (self.right - self.left) * (self.bottom - self.top)

    @property
    def slice(self) -> tuple[slice, slice]:
        return slice(self.top, self.bottom), slice(self.left, self.right)

    def contains(self, other: "Rect") -> bool:
        return (self.left <= other.left <= other.right <= self.right
                and self.top <= other.top <= other.bottom <= self.bottom)

    def clip(self, size: tuple[int, int]) -> "Rect":
        width, height = size
        return Rect(
            max(0, min(self.left, width)), max(0, min(self.top, height)),
            max(0, min(self.right, width)), max(0, min(self.bottom, height)),
        )

    def expand(self, halo: int, size: tuple[int, int]) -> "Rect":
        return Rect(self.left - halo, self.top - halo,
                    self.right + halo, self.bottom + halo).clip(size)

    def align(self, tile: int, size: tuple[int, int]) -> "Rect":
        return Rect(
            self.left // tile * tile, self.top // tile * tile,
            ceil_div(self.right, tile) * tile, ceil_div(self.bottom, tile) * tile,
        ).clip(size)

    def scale(self, amount: int) -> "Rect":
        return Rect(self.left * amount, self.top * amount,
                    self.right * amount, self.bottom * amount)

    def groups(self, tile: int) -> int:
        return (ceil_div(self.right - self.left, tile)
                * ceil_div(self.bottom - self.top, tile))


@dataclass(frozen=True)
class Plan:
    change: Rect
    source: tuple[int, int]
    change_extent_2x: Rect
    dispatch_2x: Rect
    hidden_dispatch: tuple[Rect, ...]
    groups: int
    full_groups: int


def ceil_div(numerator: int, denominator: int) -> int:
    return -(-numerator // denominator)


def plan_single_rect(size: tuple[int, int], dirty: Rect) -> Plan:
    width, height = size
    if width <= 0 or height <= 0:
        raise ValueError("The source size must be positive")
    if (dirty.left >= dirty.right or dirty.top >= dirty.bottom
        or not Rect(0, 0, width, height).contains(dirty)):
        raise ValueError("The dirty rectangle must be non-empty and in source coordinates")

    output_size = width * 2, height * 2
    actual_change = dirty.expand(LAYERS, size).scale(2)
    final_dispatch = actual_change.align(OUTPUT_TILE, output_size)
    required = Rect(final_dispatch.left // 2, final_dispatch.top // 2,
                    ceil_div(final_dispatch.right, 2), ceil_div(final_dispatch.bottom, 2))
    hidden_backwards = []
    for _ in range(LAYERS - 1):
        required = required.expand(1, size).align(FIRST_FIVE_TILE, size)
        hidden_backwards.append(required)
    hidden = tuple(reversed(hidden_backwards))
    groups = sum(rect.groups(FIRST_FIVE_TILE) for rect in hidden)
    groups += final_dispatch.groups(OUTPUT_TILE)
    full_groups = Rect(0, 0, width, height).groups(FIRST_FIVE_TILE) * LAYERS
    return Plan(dirty, size, actual_change, final_dispatch, hidden, groups, full_groups)


def bicubic_affected_extent(
    region_2x: Rect, input_size: tuple[int, int], fitted_size: tuple[int, int],
) -> Rect:
    """Inverse of the 4x4 Bicubic texture footprint in integer pixel geometry.

    The floating-point shader may need a one-pixel safety band around this
    interval. The mathematical check enumerates exact rational sample centers.
    """
    def axis(left: int, right: int, source: int, target: int) -> tuple[int, int]:
        # floor((i+.5)*source/target-.5) ranges from left-2 to right.
        numerator = 2 * target * (left - 2) + target - source
        end_numerator = 2 * target * (right + 1) + target - source
        return ceil_div(numerator, 2 * source), ceil_div(end_numerator, 2 * source)

    x0, x1 = axis(region_2x.left, region_2x.right, input_size[0], fitted_size[0])
    y0, y1 = axis(region_2x.top, region_2x.bottom, input_size[1], fitted_size[1])
    return Rect(x0, y0, x1, y1).clip(fitted_size)


def toy_layer(input_pixels: np.ndarray, target: Rect, stage: int) -> np.ndarray:
    """A 3x3 nonlinear integer convolution with the same spatial support."""
    height, width = input_pixels.shape
    x = np.arange(target.left, target.right)
    y = np.arange(target.top, target.bottom)
    result = np.zeros((len(y), len(x)), dtype=np.int32)
    for row, column in itertools.product(range(-1, 2), repeat=2):
        xx = np.clip(x + column, 0, width - 1)
        yy = np.clip(y + row, 0, height - 1)
        weight = (stage + 4 * row + 3 * column) % 7 - 2
        result += weight * input_pixels[yy[:, None], xx[None, :]]
    result = (result + stage * 3 + input_pixels[target.slice]) // 6
    return np.clip(result, 0, 511)


def full_toy_pipeline(source: np.ndarray) -> np.ndarray:
    h, w = source.shape
    target = Rect(0, 0, w, h)
    pixels = source
    for stage in range(1, LAYERS + 1):
        pixels = toy_layer(pixels, target, stage)
    return pixels.repeat(2, axis=0).repeat(2, axis=1)


def apply_partial_toy_pipeline(
    source: np.ndarray, prior_output: np.ndarray, plan: Plan,
    stale_feature_buffers: tuple[np.ndarray, np.ndarray],
) -> np.ndarray:
    width, height = plan.source
    previous = source
    previous_valid = Rect(0, 0, width, height)
    for index, rect in enumerate(plan.hidden_dispatch):
        if not previous_valid.contains(rect.expand(1, plan.source)):
            raise ValueError(f"Pass {index + 1} reads stale features around its dispatch")
        next_buffer = stale_feature_buffers[index % 2]
        next_buffer[rect.slice] = toy_layer(previous, rect, index + 1)
        previous, previous_valid = next_buffer, rect

    output_rect = plan.dispatch_2x
    source_target = Rect(output_rect.left // 2, output_rect.top // 2,
                         output_rect.right // 2, output_rect.bottom // 2)
    if not previous_valid.contains(source_target.expand(1, plan.source)):
        raise ValueError("Final pass reads stale features around its dispatch")
    output_patch = toy_layer(previous, source_target, LAYERS).repeat(2, 0).repeat(2, 1)
    output = prior_output.copy()
    output[output_rect.slice] = output_patch
    return output


def check_equality(
    size: tuple[int, int], changes: tuple[Rect, ...], random_source: np.random.Generator,
) -> int:
    w, h = size
    old = random_source.integers(0, 256, size=(h, w), dtype=np.int32)
    updated = old.copy()
    for dirty in changes:
        area = (dirty.bottom - dirty.top, dirty.right - dirty.left)
        updated[dirty.slice] = random_source.integers(0, 256, size=area, dtype=np.int32)
    result = full_toy_pipeline(old)
    expected = full_toy_pipeline(updated)
    stale = tuple(random_source.integers(100, 400, size=(h, w), dtype=np.int32)
                  for _ in range(2))
    for dirty in changes:
        result = apply_partial_toy_pipeline(updated, result, plan_single_rect(size, dirty), stale)
    return int(np.count_nonzero(expected != result))


def check_bicubic(range_random: random.Random, cases: int) -> None:
    for _ in range(cases):
        input_size = range_random.randrange(1, 140), range_random.randrange(1, 140)
        target_size = range_random.randrange(1, 140), range_random.randrange(1, 140)
        xi = range_random.randrange(input_size[0])
        yi = range_random.randrange(input_size[1])
        rect = Rect(xi, yi, range_random.randrange(xi + 1, input_size[0] + 1),
                    range_random.randrange(yi + 1, input_size[1] + 1))
        extent = bicubic_affected_extent(rect, input_size, target_size)

        def touches(i: int, src: int, dst: int, left: int, right: int) -> bool:
            floor_index = ((2 * i + 1) * src - dst) // (2 * dst)
            return any(left <= min(src - 1, max(0, floor_index + offset)) < right
                       for offset in (-1, 0, 1, 2))

        rows = [touches(i, input_size[1], target_size[1], rect.top, rect.bottom)
                for i in range(target_size[1])]
        columns = [touches(i, input_size[0], target_size[0], rect.left, rect.right)
                   for i in range(target_size[0])]
        if any(rows) and any(columns):
            if rows.index(True) != extent.top or rows[::-1].index(True) != target_size[1] - extent.bottom:
                raise ValueError("Bicubic affected rows mismatch")
            if columns.index(True) != extent.left or columns[::-1].index(True) != target_size[0] - extent.right:
                raise ValueError("Bicubic affected columns mismatch")
        elif extent.area != 0:
            raise ValueError("Bicubic reports a non-empty affected extent without a sampling overlap")


def verify(cases: int) -> dict:
    random_source = np.random.default_rng(3019)
    geometry_random = random.Random(1031)
    good = [
        ((800, 600), (Rect(45, 503, 225, 521),)),
        ((1280, 720), (Rect(74, 588, 350, 610), Rect(762, 242, 767, 246))),
        ((127, 95), (Rect(0, 0, 1, 1), Rect(126, 94, 127, 95))),
        ((31, 32), (Rect(0, 0, 31, 32),)),
        ((1, 1), (Rect(0, 0, 1, 1),)),
    ]
    for _ in range(cases):
        w, h = geometry_random.randrange(1, 180), geometry_random.randrange(1, 140)
        changes = []
        for _ in range(geometry_random.randrange(1, 4)):
            x, y = geometry_random.randrange(w), geometry_random.randrange(h)
            r, b = geometry_random.randrange(x + 1, w + 1), geometry_random.randrange(y + 1, h + 1)
            changes.append(Rect(x, y, r, b))
        good.append(((w, h), tuple(changes)))

    for size, changes in good:
        mismatch = check_equality(size, changes, random_source)
        if mismatch:
            raise ValueError(f"{mismatch} changed pixels escaped the partial plan at {size}: {changes}")
    check_bicubic(geometry_random, cases * 4)
    representative = []
    for size, updates in good[:2]:
        for update in updates:
            plan = plan_single_rect(size, update)
            report = asdict(plan)
            report["dispatch_groups_percent"] = round(plan.groups * 100 / plan.full_groups, 2)
            report["bicubic_1_5x_affected_extent"] = asdict(bicubic_affected_extent(
                plan.change_extent_2x, (size[0] * 2, size[1] * 2),
                (size[0] * 3 // 2, size[1] * 3 // 2),
            ))
            representative.append(report)
    return {
        "schema": 1,
        "scope": "Exact equality for a CPU graph with the actual 6-pass spatial footprint; no partial GPU runtime",
        "verified_cases": len(good),
        "verified_bicubic_extent_cases": cases * 4,
        "representative_plans": representative,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cases", type=int, default=70)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if not 1 <= args.cases <= 2000:
        parser.error("Cases must be 1–2000")
    try:
        result = verify(args.cases)
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n",
                            encoding="utf-8")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Validated {result['verified_cases']} plans in {args.out}")
    for plan in result["representative_plans"]:
        print(plan["source"], plan["change"], f"{plan['dispatch_groups_percent']}% of full groups")


if __name__ == "__main__":
    main()
