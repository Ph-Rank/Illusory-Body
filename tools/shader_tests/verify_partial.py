"""Compare real partial-dispatch CuNNy output with full-render D3D11 output."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess

import numpy as np
from PIL import Image

from roi_planner import Rect, bicubic_affected_extent, plan_single_rect
from verify_dialogue import bicubic_fit, compile_passes, expand_shader, make_pattern, preamble


def compile_partial(
    root: Path, fxc: Path, work: Path, min_precision: bool, reuse: bool = False,
) -> tuple[Path, Path]:
    source = root / "src/Effects/VisualNovel/CuNNy-4x16-NVL-Dialogue.hlsl"
    original_blocks = expand_shader(source)
    shifted = []
    for pass_source in original_blocks:
        code, count = re.subn(r"(Pass\d+\()group\.xy(\s*\* \d+u, tid\);)",
                              r"\1(group.xy + __vnDispatchOrigin)\2", pass_source)
        if count != 1:
            raise ValueError("The CuNNy harness cannot patch the entry point with tile offsets")
        shifted.append(code)
    base = preamble(root, min_precision)
    origin = "\ncbuffer __VnDispatchOrigin : register(b2) { uint2 __vnDispatchOrigin; };\n"
    def compile_or_validate(folder: Path, blocks: list[str], prelude: str) -> None:
        if not reuse:
            compile_passes(fxc, folder, blocks, prelude)
            return
        for index, block in enumerate(blocks, start=1):
            source_file = folder / f"pass{index}.hlsl"
            bytecode = source_file.with_suffix(".cso")
            if (source_file.read_text(encoding="utf-8") != prelude + block
                or not bytecode.is_file() or bytecode.stat().st_size == 0):
                raise ValueError(f"Compiled shader input differs from {source_file}")

    stock_root = work / "stock"
    stock_shader = stock_root / "dialogue"
    compile_or_validate(stock_shader, original_blocks, base)
    compile_or_validate(stock_root / "fit", [bicubic_fit(root)], base)
    region_root = work / "region"
    region_shader = region_root / "dialogue"
    compile_or_validate(region_shader, shifted, base + origin)
    compile_or_validate(region_root / "fit", [bicubic_fit(root, origin=True)], base + origin)
    return stock_shader, region_shader

def drive(
    runner: Path, program: Path, source: Path, output: Path, image_size: tuple[int, int],
    fit_size: tuple[int, int] | None, partial: Path | None, min_warp: bool,
) -> None:
    environment = os.environ.copy()
    environment.pop("VN_SHADER_TEST_GPU_ITERATIONS", None)
    environment.pop("VN_SHADER_TEST_PARTIAL_DIR", None)
    if partial:
        environment["VN_SHADER_TEST_PARTIAL_DIR"] = str(partial)
    invocation = subprocess.run(
        [str(runner), str(program), str(source), str(output), *(str(d) for d in image_size),
         "0", "0.60", "1", "1", "8", "1", "2", str(int(min_warp)),
         *(str(d) for d in fit_size or ())],
        env=environment, capture_output=True, text=True, check=False, timeout=45,
    )
    if invocation.returncode != 0:
        raise RuntimeError(invocation.stderr.strip() or "D3D11 partial diagnostic failed")


def check_equal(left: Path, right: Path) -> int:
    a = np.frombuffer(left.read_bytes(), dtype=np.uint8)
    b = np.frombuffer(right.read_bytes(), dtype=np.uint8)
    if a.shape != b.shape:
        raise ValueError("The D3D11 outputs have different sizes")
    return int(np.count_nonzero(a != b))


def prepare_frames(
    destination: Path, image: Image.Image, dirty_b: list[Rect], dirty_c: list[Rect],
) -> tuple[Path, Path, Path]:
    destination.mkdir(parents=True, exist_ok=True)
    pixels = np.array(image.convert("RGBA"), dtype=np.uint8)
    frame_a = destination / "frame-a.rgba"
    frame_b = destination / "frame-b.rgba"
    frame_c = destination / "frame-c.rgba"
    frame_a.write_bytes(pixels.tobytes())
    for rect in dirty_b:
        patch = pixels[rect.slice][:, :, :3]
        patch[...] = (patch + [19, 57, 104]) % 256
    frame_b.write_bytes(pixels.tobytes())
    for rect in dirty_c:
        patch = pixels[rect.slice][:, :, :3]
        patch[...] = (patch + [154, 29, 118]) % 256
    frame_c.write_bytes(pixels.tobytes())
    return frame_a, frame_b, frame_c


def prepare_plan(
    directory: Path, source_size: tuple[int, int], steps: list[list[Rect]],
    images: list[Path], fit_size: tuple[int, int] | None,
) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    lines = [str(len(steps))]
    for slot, (dirty_regions, image) in enumerate(zip(steps, images, strict=True), 1):
        (directory / f"source_{slot}.rgba").write_bytes(image.read_bytes())
        lines.append(str(len(dirty_regions)))
        for region in dirty_regions:
            plan = plan_single_rect(source_size, region)
            stages = (*plan.hidden_dispatch, plan.dispatch_2x)
            if fit_size:
                full_2x = (source_size[0] * 2, source_size[1] * 2)
                affected = bicubic_affected_extent(plan.dispatch_2x, full_2x, fit_size)
                if affected.area == 0:
                    raise ValueError("The replay case must produce a nonempty fitted update")
                stages += (affected.expand(1, fit_size).align(16, fit_size),)
            lines.extend(f"{p.left} {p.top} {p.right} {p.bottom}" for p in stages)
    (directory / "plan.txt").write_text("\n".join(lines) + "\n", encoding="ascii")


def verify_case(
    runner: Path, shaders: tuple[Path, Path], destination: Path, source: Image.Image, warp: bool,
    dirty_b: list[Rect], dirty_c: list[Rect], fit_size: tuple[int, int] | None,
    omitted_control: bool,
) -> dict:
    stock_shader, shader = shaders
    image_size = source.size
    a, b, c = prepare_frames(destination, source, dirty_b, dirty_c)
    full = [destination / f"full-{state}.rgba" for state in ("a", "b", "c")]
    for input_frame, output in zip((a, b, c), full, strict=True):
        drive(runner, stock_shader, input_frame, output, image_size, fit_size, None, warp)

    consecutive = destination / "consecutive"
    prepare_plan(consecutive, image_size, [dirty_b, dirty_c], [b, c], fit_size)
    starting_output = consecutive / "initial.rgba"
    drive(runner, shader, a, starting_output, image_size, fit_size, consecutive, warp)

    coalesced = destination / "coalesced"
    prepare_plan(coalesced, image_size, [dirty_b + dirty_c], [c], fit_size)
    drive(runner, shader, a, coalesced / "initial.rgba", image_size, fit_size, coalesced, warp)

    metrics = {
        "source_size": list(image_size),
        "fit_size": list(fit_size) if fit_size else None,
        "full_b_has_changed_bytes": check_equal(full[0], full[1]),
        "full_c_has_changed_bytes": check_equal(full[1], full[2]),
        "initial_mismatched_bytes": check_equal(full[0], starting_output),
        "partial_b_mismatched_bytes": check_equal(full[1], consecutive / "partial_1.rgba"),
        "partial_c_mismatched_bytes": check_equal(full[2], consecutive / "partial_2.rgba"),
        "coalesced_c_mismatched_bytes": check_equal(full[2], coalesced / "partial_1.rgba"),
    }
    if not metrics["full_b_has_changed_bytes"] or not metrics["full_c_has_changed_bytes"]:
        raise RuntimeError("The input changes did not produce output changes")
    if any(value for key, value in metrics.items() if key.endswith("_mismatched_bytes")):
        raise RuntimeError(f"GPU partial dispatch did not match full rendering: {metrics}")

    if omitted_control:
        incomplete = destination / "omitted-control"
        prepare_plan(incomplete, image_size, [dirty_c], [c], fit_size)
        drive(runner, shader, a, incomplete / "initial.rgba", image_size, fit_size, incomplete, warp)
        misses = check_equal(full[2], incomplete / "partial_1.rgba")
        if misses == 0:
            raise RuntimeError("The omitted-frame negative control failed to expose stale pixels")
        metrics["missing_b_rect_negative_control_bytes"] = misses
    return metrics


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=root)
    parser.add_argument("--fxc", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--dataset", type=Path)
    parser.add_argument("--min-precision", action="store_true")
    parser.add_argument("--compiled-work", type=Path,
                        help="Reuse a previous FXC run after comparing its generated HLSL.")
    parser.add_argument("--warp", action="store_true")
    parser.add_argument("--upscale", action="store_true",
                        help="Also verify 2× CuNNy followed by 1.5× Bicubic upscale.")
    args = parser.parse_args()

    try:
        destination = args.work.resolve()
        destination.mkdir(parents=True, exist_ok=True)
        shaders = compile_partial(args.repo, args.fxc, args.compiled_work or destination,
                                  args.min_precision, reuse=args.compiled_work is not None)
        odd = make_pattern((127, 95))
        odd_case = verify_case(
            args.runner, shaders, destination / "odd", odd, args.warp,
            [Rect(0, 0, 7, 6), Rect(60, 65, 78, 84)],
            [Rect(75, 77, 82, 85), Rect(112, 90, 127, 95)], None, True,
        )
        odd_upscale = None
        if args.upscale:
            odd_upscale = verify_case(
                args.runner, shaders, destination / "odd-upscale", odd, args.warp,
                [Rect(0, 0, 7, 6), Rect(60, 65, 78, 84)],
                [Rect(75, 77, 82, 85), Rect(112, 90, 127, 95)], (381, 285), True,
            )
        fit = None
        vn_upscale = None
        if args.dataset:
            with Image.open(args.dataset / "source/pan00.png") as source:
                fit = verify_case(
                    args.runner, shaders, destination / "720p-fit", source, args.warp,
                    [Rect(85, 580, 293, 610), Rect(0, 0, 10, 18)],
                    [Rect(253, 600, 376, 623), Rect(790, 265, 806, 274),
                     Rect(1266, 712, 1280, 720)], (1920, 1080), False,
                )
            if args.upscale:
                with Image.open(args.dataset / "source/adv43_complete.png") as source:
                    vn_upscale = verify_case(
                        args.runner, shaders, destination / "800x600-upscale", source, args.warp,
                        [Rect(48, 490, 272, 514), Rect(8, 0, 32, 3)],
                        [Rect(256, 504, 389, 524), Rect(789, 585, 800, 600)],
                        (2400, 1800), True,
                    )
        result = {
            "schema": 1,
            "precision": "min16float" if args.min_precision else "float32",
            "driver_type": "WARP" if args.warp else "hardware",
            "scope": "D3D11 test harness with real CuNNy 4x16 NVL, RGB range clamp, and offset dispatch",
            "software_untested_here": "WGC dirty acquisition, application integration, and timing",
            "odd_size": odd_case,
            "720p_to_1080p": fit,
            "odd_size_3x_with_bicubic_upscale": odd_upscale,
            "800x600_to_2400x1800": vn_upscale,
        }
        path = destination / "gpu-partial.json"
        path.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(path)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
