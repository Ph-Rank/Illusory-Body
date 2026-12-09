"""Test direct nearest sampling for explicitly selected bitmap text at final fit."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

import numpy as np
from PIL import Image

TOOLS_DIRECTORY = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(TOOLS_DIRECTORY / "shader_tests"))
from verify_dialogue import bicubic_fit, compile_passes, preamble

from benchmark import dialogue_weight, read_image, score_region, luma, write_json

PROTECTED_PASS = """
Texture2D<MF4> Original : register(t1);
SamplerState PointSource : register(s0);

float4 Pass1(float2 uv) {
    const float4 art = BicubicArtwork(uv);
    if (dialogueStrength <= 0.0 || dialogueLeft >= dialogueRight || dialogueTop >= dialogueBottom) {
        return art;
    }

    uint width, height;
    Original.GetDimensions(width, height);
    const float2 outside = max(
        float2(dialogueLeft, dialogueTop) - uv,
        uv - float2(dialogueRight, dialogueBottom)
    ) * float2(width, height);
    const float distance = max(outside.x, outside.y);
    float weight = dialogueStrength;
    if (distance > 0.0) {
        if (dialogueFeather <= 0.0 || distance >= dialogueFeather) {
            return art;
        }
        weight *= 1.0 - smoothstep(0.0, dialogueFeather, distance);
    }
    float3 strokes = Original.SampleLevel(PointSource, uv, 0).rgb;
    return float4(lerp(art.rgb, strokes, weight), 1.0);
}
"""


def build_variants(
    root: Path, fxc: Path, stock_cunny: Path, work: Path,
) -> tuple[Path, Path]:
    baseline = bicubic_fit(root).replace("#define paramB 0.33", "#define paramB 0.0").replace(
        "#define paramC 0.33", "#define paramC 0.5"
    )
    body = baseline.replace("float4 Pass1(float2 pos)", "float4 BicubicArtwork(float2 pos)")
    marker = "[numthreads(64, 1, 1)]"
    if body.count(marker) != 1 or body == baseline:
        raise ValueError("The known Bicubic fit wrapper changed")
    nearest = body.replace(marker, PROTECTED_PASS + "\n" + marker, 1)
    base = preamble(root, use_min_precision=False)
    programs = []
    for label, final in (("fit", baseline), ("nearest", nearest)):
        variant = work / "programs" / label
        cunny = variant / "cunny"
        cunny.mkdir(parents=True, exist_ok=True)
        for index in range(1, 7):
            name = f"pass{index}.cso"
            shutil.copyfile(stock_cunny / name, cunny / name)
        compile_passes(fxc, variant / "fit", [final], base)
        programs.append(cunny)
    return programs[0], programs[1]


def render(
    runner: Path, program: Path, source: Path, output: Path, input_size: tuple[int, int],
    output_size: tuple[int, int], bounds: list[float],
) -> Image.Image:
    environment = os.environ.copy()
    for key in ("VN_SHADER_TEST_GPU_ITERATIONS", "VN_SHADER_TEST_PARTIAL_DIR",
                "VN_SHADER_TEST_INDIRECT_DIR", "VN_SHADER_TEST_TIMING_GPU_PLAN",
                "VN_SHADER_TEST_TIMING_PEER"):
        environment.pop(key, None)
    command = [
        str(runner), str(program), str(source), str(output),
        *(str(x) for x in input_size), *(str(x) for x in bounds), "8", "1", "0", "0",
        *(str(x) for x in output_size),
    ]
    run = subprocess.run(command, env=environment, capture_output=True, text=True, timeout=45,
                         check=False)
    if run.returncode:
        raise RuntimeError(f"D3D11 render failed: {run.stderr}")
    return Image.frombytes("RGBA", output_size, output.read_bytes()).convert("RGB")


def compare_case(
    runner: Path, programs: tuple[Path, Path], source: Image.Image, original: dict,
    target: Path, dataset: Path, scale: int, temporal_cache: dict,
) -> dict:
    name = original["name"]
    input_size = source.size
    output_size = tuple(d * scale for d in input_size)
    src = target / "source.rgba"
    dst = target / "target.rgba"
    src.write_bytes(source.convert("RGBA").tobytes())
    bounds = original["dialogue"]
    stock, protected = (render(runner, program, src, dst, input_size, output_size, bounds)
                        for program in programs)

    reference = source.resize(output_size, Image.Resampling.NEAREST)
    mask = dialogue_weight(output_size, input_size, bounds, 8.0)
    rendered = np.asarray(protected)
    baseline = np.asarray(stock)
    exact = np.asarray(reference)
    area = mask == 1
    outside = mask == 0
    region_differences = int(np.count_nonzero(rendered[area] != exact[area]))
    border_differences = int(np.count_nonzero(rendered[outside] != baseline[outside]))
    if region_differences or border_differences:
        raise ValueError(f"Unexpected baseline divergence inside/outside at {name} {scale}×")

    text = original["text_probe"]
    note = {
        "fixture": name,
        "scale": scale,
        "input_size": list(input_size),
        "output_size": list(output_size),
        "protected_samples_changed_from_full": int(np.count_nonzero(rendered[area] != baseline[area])),
        "inside_source_nearest_mismatches": region_differences,
        "outside_stock_mismatches": border_differences,
    }
    if scale == 2:
        expected = luma(read_image(dataset / "reference" / f"{name}.png", output_size))
        note["true_2x_reference_probe"] = {
            "stock": score_region(luma(stock), expected, text),
            "protected": score_region(luma(protected), expected, text),
        }

    # A pan and a reveal both change captured pixels. Direct nearest should
    # reproduce the current source text box, without inventing extra changes.
    pair = original["sequence"], scale
    if pair in temporal_cache:
        previous_name, previous = temporal_cache[pair]
        difference = rendered[area].astype(np.int16) - previous.astype(np.int16)
        expected = exact[area].astype(np.int16) - previous.astype(np.int16)
        note["prior_fixture"] = previous_name
        note["protected_delta_mismatches"] = int(np.count_nonzero(difference != expected))
        note["protected_delta_changed_bytes"] = int(np.count_nonzero(expected))
    temporal_cache[pair] = name, rendered[area]

    if name in {"bitmap43_complete", "bitmap_pan01"}:
        stock.save(target / f"{name}-{scale}x-full.png")
        protected.save(target / f"{name}-{scale}x-nearest-text.png")
    return note


def main() -> None:
    root = TOOLS_DIRECTORY.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=root)
    parser.add_argument("--fxc", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--upstream-compiled", type=Path, required=True)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    try:
        target = args.work.resolve()
        target.mkdir(parents=True, exist_ok=False)
        programs = build_variants(args.repo, args.fxc, args.upstream_compiled, target)
        manifest = json.loads((args.dataset / "manifest.json").read_text(encoding="utf-8"))
        allowed = {
            "adv43_complete", "bitmap43_partial", "bitmap43_complete",
            "bitmap_pan00", "bitmap_pan01",
        }
        results = []
        prior = {}
        for original in manifest["scenes"]:
            if original["name"] not in allowed:
                continue
            source = read_image(args.dataset / "source" / f'{original["name"]}.png',
                                (original["width"], original["height"]))
            for scale in (2, 3):
                results.append(compare_case(args.runner, programs, source, original, target,
                                            args.dataset, scale, prior))
        if {record["fixture"] for record in results} != allowed:
            raise ValueError("The dataset does not contain the required antialias, bitmap and pan fixtures")
        output = target / "bitmap-proof.json"
        write_json(output, {
            "schema": 1,
            "scope": ("Actual D3D11 experimental final pass reading the 2× CuNNy art and original "
                      "source textures. Manual text box at exact integer scales. No app mode, "
                      "capture, shipping algorithm, or timing implied."),
            "results": results,
        })
        print(output)
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
