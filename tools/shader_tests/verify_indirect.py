"""Exercise actual GPU-owned CuNNy/Bicubic dispatch with no planning readback."""

import argparse
from collections.abc import Callable
import json
import os
from pathlib import Path
import re
import subprocess

import numpy as np
from PIL import Image

from roi_planner import Rect, bicubic_affected_extent, ceil_div, plan_single_rect
from verify_dialogue import bicubic_fit, compile_passes, expand_shader, make_pattern, preamble
from verify_partial import check_equal, compile_partial


def compile_indirect(
    root: Path, fxc: Path, work: Path, min_precision: bool, stock_effect: bool = False,
) -> Path:
    base = preamble(root, min_precision)
    effect = ("CuNNy2/CuNNy-4x16-NVL.hlsl" if stock_effect
              else "VisualNovel/CuNNy-4x16-NVL-Dialogue.hlsl")
    source = root / "src/Effects" / effect
    origin_declaration = "\nByteAddressBuffer __vnIndirectOrigins : register(t15);\n"
    cu_nny = []
    for index, shader in enumerate(expand_shader(source)):
        code, changed = re.subn(
            r"(Pass\d+\()group\.xy(\s*\* \d+u, tid\);)",
            lambda match: (match[1] + f"(group.xy + __vnIndirectOrigins.Load2({index * 8}))"
                           + match[2]),
            shader,
        )
        if changed != 1:
            raise ValueError("Could not apply GPU origin to CuNNy pass")
        cu_nny.append(code)
    fit = bicubic_fit(root)
    fit = fit.replace("(gid.xy << 4u)", "((gid.xy + __vnIndirectOrigins.Load2(48)) << 4u)")
    if fit.count("__vnIndirectOrigins.Load2") != 1:
        raise ValueError("Could not locate the exact Bicubic dispatch coordinates")

    cu_nny_dir = work / "dialogue"
    compile_passes(fxc, cu_nny_dir, cu_nny, base + origin_declaration)
    compile_passes(fxc, work / "fit", [fit], base + origin_declaration)

    compile_planner(root, fxc, work / "planner")
    return cu_nny_dir


def compile_planner(root: Path, fxc: Path, planner_dir: Path,
                    transform: Callable[[str], str] | None = None) -> None:
    planner_dir.mkdir(parents=True, exist_ok=True)
    planner_source = planner_dir / "planner.hlsl"
    source = (root / "tools/shader_tests/single_region_v1.hlsl").read_text(encoding="utf-8")
    planner_source.write_text(transform(source) if transform else source, encoding="utf-8")
    for entry in ("Compare", "Plan"):
        destination = planner_dir / f"{entry.lower()}.cso"
        command = [str(fxc), "/nologo", "/T", "cs_5_0", "/E", entry, "/O3",
                   "/Fo", str(destination), str(planner_source)]
        result = subprocess.run(command, capture_output=True, timeout=30, check=False, text=True)
        (planner_dir / f"{entry.lower()}.log").write_text(
            result.stdout + result.stderr, encoding="utf-8",
        )
        if result.returncode or not destination.is_file():
            raise RuntimeError(f"FXC rejected indirect {entry}: {result.stdout} {result.stderr}")


def native_case(
    runner: Path, program: Path, source: Path, result: Path, size: tuple[int, int],
    fit: tuple[int, int] | None, indirect: Path | None, warp: bool,
    compiled_planner: Path | None = None,
    multi_region: bool = False,
) -> dict | None:
    environment = os.environ.copy()
    for key in ("VN_SHADER_TEST_GPU_ITERATIONS", "VN_SHADER_TEST_PARTIAL_DIR",
                "VN_SHADER_TEST_INDIRECT_DIR", "VN_SHADER_TEST_COMPILED_PLANNER",
                "VN_SHADER_TEST_MULTI_PLAN"):
        environment.pop(key, None)
    if indirect is not None:
        environment["VN_SHADER_TEST_INDIRECT_DIR"] = str(indirect)
    if compiled_planner is not None:
        environment["VN_SHADER_TEST_COMPILED_PLANNER"] = str(compiled_planner)
    if multi_region:
        environment["VN_SHADER_TEST_MULTI_PLAN"] = "1"
    command = [
        str(runner), str(program), str(source), str(result), *(str(d) for d in size),
        "0", "0.60", "1", "1", "8", "1", "2", str(int(warp)), *(str(d) for d in fit or ()),
    ]
    run = subprocess.run(command, env=environment, capture_output=True, text=True,
                         timeout=45, check=False)
    if run.returncode:
        raise RuntimeError(run.stderr.strip() or f"D3D11 run failed for {program}")
    selected = next((line.split()[1:] for line in run.stdout.splitlines()
                     if line.startswith("GPU_ADAPTER ")), None)
    if selected is None:
        return None
    vendor_id, device_id, min_precision_flags = (int(value) for value in selected)
    return {"vendor_id": f"0x{vendor_id:04X}", "device_id": f"0x{device_id:04X}",
            "min_precision_flags": min_precision_flags}


def expected_groups(
    before: np.ndarray, after: np.ndarray, fit: tuple[int, int] | None,
) -> tuple[str, list[tuple[int, int]]]:
    height, width = before.shape[:2]
    source = width, height
    full = [(ceil_div(width, 8), ceil_div(height, 8))] * 6
    if fit:
        full += [(ceil_div(fit[0], 16), ceil_div(fit[1], 16))]
    y, x = np.nonzero(np.any(before != after, axis=2))
    if len(x) == 0:
        return "unchanged", [(0, 0)] * len(full)
    bounds = Rect(int(x.min()), int(y.min()), int(x.max()) + 1, int(y.max()) + 1)
    coarse = bounds.align(16, source)
    geometry = plan_single_rect(source, coarse)

    def groups(rect: Rect, tile_size: int) -> tuple[int, int]:
        return ceil_div(rect.right - rect.left, tile_size), ceil_div(rect.bottom - rect.top, tile_size)

    regional = [groups(patch, 8) for patch in geometry.hidden_dispatch]
    regional += [groups(geometry.dispatch_2x, 16)]
    if fit:
        footprint = bicubic_affected_extent(geometry.dispatch_2x, (width * 2, height * 2), fit)
        regional += [groups(footprint.expand(1, fit).align(16, fit), 16)]
    if sum(x * y for x, y in regional) * 100 >= sum(x * y for x, y in full) * 60:
        return "full", full
    return "regional", regional


def fixture_sequence(source: Image.Image) -> list[np.ndarray]:
    width, height = source.size
    a = np.array(source.convert("RGBA"))
    b = a.copy()
    roi = (slice(height // 4, height // 4 + 3), slice(width // 4, width // 4 + 7))
    b[roi][:, :, :3] ^= np.uint8(80)
    c = b.copy()
    c[(height * 7) // 8:, width - 7:, 0] ^= np.uint8(49)
    # Updating opposite corners spans enough of the frame to force one full dispatch.
    d = c.copy()
    d[:2, :4, :3] ^= np.uint8(196)
    d[-2:, -4:, :3] ^= np.uint8(118)
    return [a, b, b, c, d]


def verify_case(
    runner: Path, stock: Path, indirect: Path, work: Path, source: Image.Image,
    fit: tuple[int, int] | None, warp: bool, compiled_planner: Path | None = None,
) -> dict:
    work.mkdir(parents=True, exist_ok=True)
    frames = fixture_sequence(source)
    records = []
    initial = work / "source_0.rgba"
    initial.write_bytes(frames[0].tobytes())
    (work / "frames.txt").write_text(f"{len(frames) - 1}\n", encoding="ascii")
    for index, frame in enumerate(frames[1:], 1):
        (work / f"source_{index}.rgba").write_bytes(frame.tobytes())
    adapter = native_case(runner, indirect, initial, work / "indirect_0.rgba", source.size,
                          fit, work, warp, compiled_planner)
    if compiled_planner and adapter is None:
        raise RuntimeError("The emitted-bytecode test requires a runner that reports its DXGI adapter")
    preceding_full = None
    for index in range(len(frames)):
        input_path = work / f"source_{index}.rgba"
        full_path = work / f"full_{index}.rgba"
        full_adapter = native_case(runner, stock, input_path, full_path, source.size, fit,
                                   None, warp, compiled_planner)
        if full_adapter != adapter:
            raise RuntimeError(f"Render pair selected different DXGI adapters: {adapter}, {full_adapter}")
        differences = check_equal(full_path, work / f"indirect_{index}.rgba")
        if differences:
            raise RuntimeError(f"GPU-owned plan left {differences} incorrect bytes in frame {index}")
        if index:
            mode, expected = expected_groups(frames[index - 1], frames[index], fit)
            changed_bytes = check_equal(preceding_full, full_path)
            if bool(changed_bytes) != (mode != "unchanged"):
                raise RuntimeError(f"Full-frame reference does not respond to frame {index} ({mode})")
            actual = np.loadtxt(work / f"args_{index}.txt", dtype=np.uint32).reshape((7, 3))
            if any((int(counts[0]), int(counts[1]), int(counts[2])) != (x, y, 1)
                   for counts, (x, y) in zip(actual[:len(expected)], expected, strict=True)):
                raise RuntimeError(f"GPU emitted wrong {mode} args for frame {index}: {actual}")
            records.append({"frame": index, "mode": mode, "groups": sum(x * y for x, y in expected),
                            "mismatched_bytes": differences, "changed_reference_bytes": changed_bytes})
        else:
            red = np.frombuffer(full_path.read_bytes(), np.uint8)[::4]
            if red.min() == red.max():
                raise RuntimeError("Full-frame reference lost all red-channel variation")
        preceding_full = full_path
    if {record["mode"] for record in records} != {"regional", "unchanged", "full"}:
        raise RuntimeError("Test did not exercise all three indirect dispatch modes")
    return {"source": list(source.size), "fit": list(fit) if fit else None,
            "adapter": adapter, "results": records}


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=root)
    parser.add_argument("--fxc", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--stock-work", type=Path)
    mode.add_argument("--stock-effect", action="store_true",
                      help="Verify the unchanged upstream 4x16-NVL weights and final kernel.")
    mode.add_argument("--compiled-work", type=Path,
                      help="Use Magpie EffectCompiler CSOs exported by CunnyEffectAbiTests.")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--dataset", type=Path)
    parser.add_argument("--min-precision", action="store_true")
    parser.add_argument("--warp", action="store_true")
    args = parser.parse_args()
    try:
        work = args.work.resolve()
        compiled_planner = None
        if args.compiled_work:
            emitted = args.compiled_work.resolve() / ("emitted-min16" if args.min_precision
                                                       else "emitted-fp32")
            stock = emitted / "full/cunny"
            indirect = emitted / "indirect/cunny"
            compiled_planner = work / "planner"
            compile_planner(args.repo, args.fxc, compiled_planner)
        elif args.stock_effect:
            stock = work / "full-stock" / "cunny"
            original = args.repo / "src/Effects/CuNNy2/CuNNy-4x16-NVL.hlsl"
            base = preamble(args.repo, args.min_precision)
            compile_passes(args.fxc, stock, expand_shader(original), base)
            compile_passes(args.fxc, stock.parent / "fit", [bicubic_fit(args.repo)], base)
        elif args.stock_work:
            stock, _ = compile_partial(args.repo, args.fxc, args.stock_work.resolve(),
                                       args.min_precision, reuse=True)
        if not args.compiled_work:
            indirect = compile_indirect(args.repo, args.fxc, work / "programs", args.min_precision,
                                        args.stock_effect)
        odd = make_pattern((127, 95))
        cases = [
            verify_case(args.runner, stock, indirect, work / "odd", odd, None, args.warp,
                        compiled_planner),
            verify_case(args.runner, stock, indirect, work / "odd-upscale", odd, (381, 285),
                        args.warp, compiled_planner),
        ]
        if args.dataset:
            with Image.open(args.dataset / "source/adv43_complete.png") as source:
                cases.append(verify_case(args.runner, stock, indirect, work / "800x600-upscale",
                                         source, (2400, 1800), args.warp, compiled_planner))
        output = work / "indirect.json"
        output.write_text(json.dumps({
            "schema": 1,
            "adapter_type": "WARP" if args.warp else "Hardware",
            "requested_vendor": os.environ.get("VN_SHADER_TEST_VENDOR"),
            "shader_precision": "min16float" if args.min_precision else "float32",
            "stock_cunny": args.stock_effect or bool(args.compiled_work),
            "bytecode_source": "Magpie EffectCompiler" if args.compiled_work else "Standalone FXC",
            "input_format": "BGRA8 UNORM" if os.environ.get("VN_SHADER_TEST_BGRA8") == "1"
                            else "RGBA8 UNORM",
            "scope": "FXC CuNNy/Bicubic and GPU plan arguments. Diagnostic readback occurs after rendering; no app capture or timing.",
            "cases": cases,
        }, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(output)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
