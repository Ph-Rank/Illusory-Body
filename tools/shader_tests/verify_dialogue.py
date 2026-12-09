"""Compile the actual CuNNy passes with FXC and check D3D11 outputs."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import subprocess
import sys
from time import perf_counter

import numpy as np
from PIL import Image

TOOLS_DIRECTORY = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(TOOLS_DIRECTORY / "visual_bench"))
from benchmark import dialogue_weight, write_json

PASS_HEADER = re.compile(r"^\s*//!PASS (\d+)\s*$", re.MULTILINE)
COMMON_HEADER = re.compile(r"^\s*//!COMMON\s*$", re.MULTILINE)
CONSTANTS = """cbuffer Constants : register(b0) {
    uint2 __inputSize;
    uint2 __outputSize;
    float2 __inputPt;
    float2 __outputPt;
    float2 __scale;
    float2 _padScale;
    float dialogueLeft;
    float dialogueTop;
    float dialogueRight;
    float dialogueBottom;
    float dialogueFeather;
    float dialogueStrength;
    int dialogueMode;
};
"""
BILINEAR = """void Pass1(uint2 blockStart, uint3 tid) {
    const uint2 pixel = (Rmp8x8(tid.x) << 1) + blockStart;
    if (any(pixel >= GetOutputSize())) {
        return;
    }
    const float2 outPt = GetOutputPt();
    const float2 pos = (float2(pixel) + 0.5) * outPt;
    OUTPUT[pixel] = MF4(INPUT.SampleLevel(SL, pos, 0).rgb, 1.0);
    OUTPUT[pixel + uint2(1, 0)] = MF4(INPUT.SampleLevel(SL, pos + float2(1, 0) * outPt, 0).rgb, 1.0);
    OUTPUT[pixel + uint2(0, 1)] = MF4(INPUT.SampleLevel(SL, pos + float2(0, 1) * outPt, 0).rgb, 1.0);
    OUTPUT[pixel + uint2(1, 1)] = MF4(INPUT.SampleLevel(SL, pos + float2(1, 1) * outPt, 0).rgb, 1.0);
}
"""


def preamble(source_root: Path, use_min_precision: bool) -> str:
    compiler = (source_root / "src/Magpie.Core/EffectCompiler.cpp").read_text(encoding="utf-8")
    blocks = re.findall(r'(?m)^\s*result\.append\(R"\((.*?)\)"\);', compiler, re.DOTALL)
    helpers = next(block for block in blocks if block.startswith("uint __Bfe"))
    mul_add = next(block for block in blocks if block.startswith("MF2 MulAdd"))
    float_type = "min16float" if use_min_precision else "float"
    macros = [f"#define MF {float_type}"]
    for width in range(1, 5):
        macros.append(f"#define MF{width} {float_type}{width}")
        for height in range(1, 5):
            macros.append(f"#define MF{width}x{height} {float_type}{width}x{height}")
    return "\n".join(macros) + "\n" + CONSTANTS + helpers + mul_add


def assemble(
    common: str, body: str, number: int, inputs: list[str], outputs: list[str], block: int,
) -> str:
    bindings = [
        f"Texture2D<MF4> {name} : register(t{slot});"
        for slot, name in enumerate(inputs)
    ]
    bindings.extend(
        f"RWTexture2D<unorm MF4> {name} : register(u{slot});"
        for slot, name in enumerate(outputs)
    )
    bindings += ["SamplerState SP : register(s0);", "SamplerState SL : register(s1);"]
    entry = (
        "\n[numthreads(64, 1, 1)]\n"
        "void Entry(uint3 group : SV_GroupID, uint3 tid : SV_GroupThreadID) {\n"
        f"    Pass{number}(group.xy * {block}u, tid);\n"
        "}\n"
    )
    return "\n".join(bindings) + "\n" + common + body + entry


def expand_shader(shader_path: Path) -> list[str]:
    shader = shader_path.read_text(encoding="utf-8")
    blocks = re.split(PASS_HEADER, shader)
    if len(blocks) != 13:
        raise ValueError(f"Expected six passes in {shader_path}")
    common_header = COMMON_HEADER.search(blocks[0])
    if common_header is None:
        raise ValueError(f"No common block in {shader_path}")
    common = blocks[0][common_header.end():].split("//!TEXTURE", 1)[0]
    result = []
    for index in range(1, len(blocks), 2):
        number = int(blocks[index])
        pass_source = blocks[index + 1]

        def values(tag: str) -> list[str]:
            match = re.search(r"^//!" + tag + r" (.+)$", pass_source, re.MULTILINE)
            if match is None:
                raise ValueError(f"Missing {tag} in pass {number}")
            return [value.strip() for value in match[1].split(",")]

        result.append(assemble(
            common, pass_source, number, values("IN"), values("OUT"),
            int(values("BLOCK_SIZE")[0]),
        ))
    return result


def compile_passes(fxc: Path, program_dir: Path, source_blocks: list[str], prelude: str) -> None:
    program_dir.mkdir(parents=True, exist_ok=True)

    def compile_index(index: int) -> None:
        source = program_dir / f"pass{index + 1}.hlsl"
        output = source.with_suffix(".cso")
        source.write_text(prelude + source_blocks[index], encoding="utf-8")
        compile_result = subprocess.run(
            [str(fxc), "/nologo", "/T", "cs_5_0", "/E", "Entry", "/O3", "/Fo",
             str(output), str(source)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace",
            check=False, timeout=30,
        )
        source.with_suffix(".log").write_text(compile_result.stdout, encoding="utf-8")
        if compile_result.returncode != 0 or not output.is_file():
            raise RuntimeError(f"FXC failed for {source}: {compile_result.stdout}")

    with ThreadPoolExecutor(max_workers=3) as pool:
        list(pool.map(compile_index, range(len(source_blocks))))


def bicubic_fit(root: Path, origin: bool = False) -> str:
    source_path = root / "src/Effects/Bicubic.hlsl"
    source = source_path.read_text(encoding="utf-8")
    body_start = source.find("float weight(float x)")
    if body_start < 0:
        raise ValueError(f"Missing Bicubic shader body in {source_path}")
    compiler = (root / "src/Magpie.Core/EffectCompiler.cpp").read_text(encoding="utf-8")
    wrapper_start = compiler.index('result.append(fmt::format(R"([numthreads(64, 1, 1)]')
    wrapper_text = compiler[wrapper_start:].split(')", passIdx, outputSize', maxsplit=1)
    if len(wrapper_text) != 2:
        raise ValueError("Could not extract actual MagpieFX PS-style wrapper")
    wrapper = wrapper_text[0].split('R"(', maxsplit=1)[1]
    group = "(gid.xy + __vnDispatchOrigin)" if origin else "gid.xy"
    entry = wrapper.format(1, "__outputSize", "__outputPt", "OUTPUT", group)
    entry = entry.replace("void __M(", "void Entry(", 1)
    header = """Texture2D<MF4> INPUT : register(t0);
RWTexture2D<unorm MF4> OUTPUT : register(u0);
SamplerState sam : register(s1);
#define paramB 0.33
#define paramC 0.33
"""
    return header + source[body_start:] + "\n" + entry

def compile_all(root: Path, work: Path, fxc: Path, use_min_precision: bool) -> dict[str, Path]:
    programs = {
        "upstream": expand_shader(root / "src/Effects/CuNNy2/CuNNy-4x16-NVL.hlsl"),
        "dialogue": expand_shader(root / "src/Effects/VisualNovel/CuNNy-4x16-NVL-Dialogue.hlsl"),
        "bilinear": [assemble("", BILINEAR, 1, ["INPUT"], ["OUTPUT"], 16)],
        "fit": [bicubic_fit(root)],
    }
    prelude = preamble(root, use_min_precision)
    compiled = {}
    for name, blocks in programs.items():
        compiled[name] = work / "cso" / name
        compile_passes(fxc, compiled[name], blocks, prelude)
    return compiled


def make_pattern(size: tuple[int, int]) -> Image.Image:
    width, height = size
    rows, columns = np.indices((height, width), dtype=np.uint32)
    colors = np.stack(
        ((rows * 3 + columns * 7) % 255, (rows ^ columns) * 17 % 255,
         (rows * rows + columns * columns) % 255),
        axis=2,
    )
    return Image.fromarray(colors.astype(np.uint8))


def render(
    runner: Path, program: Path, source_raw: Path, output_raw: Path, size: tuple[int, int],
    rect: list[float], feather: float, strength: float, bilinear: bool, warp: bool,
    fit_size: tuple[int, int] | None = None, range_clamp: bool = False,
) -> np.ndarray:
    stdout = subprocess.run(
        [str(runner), str(program), str(source_raw), str(output_raw), str(size[0]), str(size[1]),
         *(str(bound) for bound in rect), str(feather), str(strength),
         str(2 if range_clamp else int(bilinear)),
         str(int(warp)), *(str(dim) for dim in fit_size or ())],
        capture_output=True, text=True, check=False, timeout=45,
    )
    if stdout.returncode != 0:
        raise RuntimeError(f"{program.name} renderer failed: {stdout.stderr}")
    raw = output_raw.read_bytes()
    output_width, output_height = fit_size or (size[0] * 2, size[1] * 2)
    return np.frombuffer(raw, dtype=np.uint8).reshape((output_height, output_width, 4))


def max_difference(actual: np.ndarray, expected: np.ndarray) -> int:
    if actual.size == 0:
        return 0
    return int(np.max(np.abs(actual.astype(np.int16) - expected.astype(np.int16))))


def local_range(source: Image.Image) -> tuple[np.ndarray, np.ndarray]:
    pixels = np.asarray(source.convert("RGBA"))
    width, height = source.size
    x = np.floor((np.arange(width * 2) + 0.5) / 2 - 0.5).astype(np.int32)
    y = np.floor((np.arange(height * 2) + 0.5) / 2 - 0.5).astype(np.int32)
    columns = [np.clip(x + offset, 0, width - 1) for offset in range(2)]
    rows = [np.clip(y + offset, 0, height - 1) for offset in range(2)]
    corners = np.stack([pixels[row[:, None], col[None, :]] for row in rows for col in columns])
    return corners.min(axis=0), corners.max(axis=0)


def verify(
    runner: Path, programs: dict[str, Path], work: Path, source: Image.Image,
    roi: list[float], warp: bool, exercise_bounds: bool,
) -> tuple[dict[str, int], dict[str, np.ndarray]]:
    work.mkdir(parents=True, exist_ok=True)
    source_raw = work / "source.rgba"
    output_raw = work / "readback.rgba"
    source_raw.write_bytes(source.convert("RGBA").tobytes())
    size = source.size

    def generate(program: str, rect: list[float], feather: float, strength: float,
                 range_clamp: bool = False) -> np.ndarray:
        return render(runner, programs[program], source_raw, output_raw, size,
                      rect, feather, strength, program == "bilinear", warp,
                      range_clamp=range_clamp)

    full = [0.0, 0.0, 1.0, 1.0]
    upstream = generate("upstream", full, 0.0, 0.0)
    independent_bilinear = generate("bilinear", full, 0.0, 0.0)
    protected = generate("dialogue", roi, 8.0, 1.0)
    bounded = generate("dialogue", roi, 8.0, 1.0, range_clamp=True)
    full_protection = generate("dialogue", full, 8.0, 1.0)
    weight = dialogue_weight((size[0] * 2, size[1] * 2), size, roi, 8.0)
    samples_outside = weight == 0
    samples_inside = weight == 1
    expected = np.rint(
        (1.0 - weight[:, :, None]) * upstream.astype(np.float32)
        + weight[:, :, None] * independent_bilinear.astype(np.float32)
    ).astype(np.uint8)
    local_min, local_max = local_range(source)
    explicit_clamp = np.clip(upstream, local_min, local_max)
    expected_bounded = np.rint(
        (1.0 - weight[:, :, None]) * upstream.astype(np.float32)
        + weight[:, :, None] * explicit_clamp.astype(np.float32)
    ).astype(np.uint8)
    observed = {
        "outside_max_error": max_difference(protected[samples_outside], upstream[samples_outside]),
        "inside_max_error": max_difference(
            protected[samples_inside], independent_bilinear[samples_inside],
        ),
        "feather_max_error": max_difference(protected, expected),
        "full_max_error": max_difference(full_protection, independent_bilinear),
        "range_clamp_inside_max_error": max_difference(
            bounded[samples_inside], explicit_clamp[samples_inside],
        ),
        "range_clamp_outside_max_error": max_difference(
            bounded[samples_outside], upstream[samples_outside],
        ),
        "range_clamp_feather_max_error": max_difference(bounded, expected_bounded),
    }
    if exercise_bounds:
        zero = generate("dialogue", roi, 8.0, 0.0)
        invalid = generate("dialogue", [0.8, 0.7, 0.3, 0.1], 8.0, 1.0)
        zero_clamp = generate("dialogue", roi, 8.0, 0.0, range_clamp=True)
        full_clamp = generate("dialogue", full, 8.0, 1.0, range_clamp=True)
        edge_box = [0, 0.65, 1, 1]
        edge = generate("dialogue", edge_box, 0.0, 1.0)
        border_weights = dialogue_weight((size[0] * 2, size[1] * 2), size, edge_box, 0.0)
        edge_expected = np.where(border_weights[:, :, None] == 1, independent_bilinear, upstream)
        observed.update({
            "zero_strength_max_error": max_difference(zero, upstream),
            "invalid_box_max_error": max_difference(invalid, upstream),
            "range_clamp_disabled_max_error": max_difference(zero_clamp, upstream),
            "range_clamp_full_max_error": max_difference(full_clamp, explicit_clamp),
            "zero_feather_edge_max_error": max_difference(edge, edge_expected),
            "opaque_output_alpha_error": 255 - int(protected[:, :, 3].min()),
        })
    failures = [
        f"{key}={value}"
        for key, value in observed.items()
        if value > (0 if key in {"outside_max_error", "zero_strength_max_error",
                                "invalid_box_max_error", "opaque_output_alpha_error",
                                "range_clamp_outside_max_error",
                                "range_clamp_disabled_max_error"} else 1)
    ]
    if failures:
        raise RuntimeError("Shader output invariant failed: " + ", ".join(failures))
    return observed, {"upstream": upstream, "dialogue": protected,
                      "range-clamp": bounded, "bilinear": independent_bilinear}


def verify_fit(
    runner: Path, programs: dict[str, Path], work: Path, source: Image.Image,
    roi: list[float], fit_size: tuple[int, int], warp: bool,
) -> dict:
    work.mkdir(parents=True, exist_ok=True)
    source_raw = work / "source.rgba"
    output_raw = work / "readback.rgba"
    source_raw.write_bytes(source.convert("RGBA").tobytes())

    def generate(program: str, area: list[float], strength: float) -> np.ndarray:
        return render(runner, programs[program], source_raw, output_raw, source.size,
                      area, 8.0, strength, program == "bilinear", warp, fit_size)

    original = generate("upstream", roi, 0.0)
    disabled = generate("dialogue", roi, 0.0)
    protected = generate("dialogue", roi, 1.0)
    bilinear = generate("bilinear", roi, 0.0)
    full = generate("dialogue", [0.0, 0.0, 1.0, 1.0], 1.0)

    # Exclude Bicubic's footprint around the feather and keep full-frame
    # checks for the separately disabled/full-protection endpoints.
    l, t, r, b = roi
    pad_x, pad_y = 2.0 / source.width, 2.0 / source.height
    inset = [l + pad_x, t + pad_y, r - pad_x, b - pad_y]
    outset = [max(0.0, l - pad_x), max(0.0, t - pad_y),
              min(1.0, r + pad_x), min(1.0, b + pad_y)]
    inside = dialogue_weight(fit_size, source.size, inset, 0.0) == 1
    outside = dialogue_weight(fit_size, source.size, outset, 8.0) == 0
    if not np.any(inside) or not np.any(outside):
        raise ValueError("Fitted sample needs unambiguous inside and outside pixels")

    metrics = {
        "input_size": list(source.size),
        "native_2x_size": [source.width * 2, source.height * 2],
        "fit_size": list(fit_size),
        "disabled_max_error": max_difference(disabled, original),
        "full_max_error": max_difference(full, bilinear),
        "inside_far_from_boundary_max_error": max_difference(protected[inside], bilinear[inside]),
        "outside_far_from_feather_max_error": max_difference(protected[outside], original[outside]),
    }
    if any(error for key, error in metrics.items() if key.endswith("_max_error")):
        raise RuntimeError(f"Bicubic fit invariant failed: {metrics}")
    for method, output in {"upstream": original, "bilinear": bilinear,
                           "dialogue": protected}.items():
        Image.fromarray(output).save(work / f"{method}-fit.png")
    return metrics


def main() -> None:
    root_path = TOOLS_DIRECTORY.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=root_path)
    parser.add_argument("--fxc", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--dataset", type=Path)
    parser.add_argument("--warp", action="store_true")
    parser.add_argument("--min-precision", action="store_true")
    args = parser.parse_args()

    start = perf_counter()
    try:
        work = args.work.resolve()
        programs = compile_all(args.repo, work, args.fxc, args.min_precision)
        pattern = make_pattern((127, 95))
        invariants, _ = verify(args.runner, programs, work / "scratch", pattern,
                               [0.10, 0.52, 0.94, 0.91], args.warp, True)
        fit_result = verify_fit(args.runner, programs, work / "odd-fit", pattern,
                                [0.10, 0.52, 0.94, 0.91], (193, 144), args.warp)
        dataset_results = []
        vn_fit_result = None
        if args.dataset is not None:
            manifest = json.loads((args.dataset / "manifest.json").read_text(encoding="utf-8"))
            for scene in manifest["scenes"]:
                with Image.open(args.dataset / "source" / f'{scene["name"]}.png') as source:
                    measurements, rendered = verify(
                        args.runner, programs, work / "scratch", source,
                        scene["dialogue"], args.warp, False,
                    )
                    if scene["name"] == "pan00":
                        vn_fit_result = verify_fit(
                            args.runner, programs, work / "720p-fit",
                            source, scene["dialogue"], (1920, 1080), args.warp,
                        )
                dataset_results.append({"scene": scene["name"], **measurements})
                for variant, pixels in rendered.items():
                    destination = work / "frames" / variant
                    destination.mkdir(parents=True, exist_ok=True)
                    Image.fromarray(pixels).save(destination / f'{scene["name"]}.png')

        report = {
            "schema": 1,
            "precision": "min16float" if args.min_precision else "float32",
            "driver_type": "WARP" if args.warp else "hardware",
            "test_path": "FXC cs_5_0 and D3D11 compute dispatch with staging readback",
            "scope": "Shader math only; uses bench bindings and no capture, presentation or mouse input",
            "odd_size_pattern": {"input_size": [127, 95], **invariants},
            "dataset": dataset_results,
            "bicubic_fit_odd_size": fit_result,
            "bicubic_fit_720p_to_1080p": vn_fit_result,
            "wall_seconds_including_setup_and_io": round(perf_counter() - start, 3),
        }
        write_json(work / "invariants.json", report)
    except (OSError, ValueError, RuntimeError, KeyError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")
    print(f"Validated shader output in {work / 'invariants.json'}")


if __name__ == "__main__":
    main()
