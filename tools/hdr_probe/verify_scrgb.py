"""Compare offscreen D3D11 FP16 scRGB conversion with a float64 sRGB reference."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image, ImageCms, ImageDraw


WHITE_NITS = 80.0
KNEE = 0.75
LUMA = np.array([0.2126, 0.7152, 0.0722])


def decode_srgb(encoded: np.ndarray) -> np.ndarray:
    return np.where(encoded <= 0.04045, encoded / 12.92, ((encoded + 0.055) / 1.055) ** 2.4)


def encode_srgb(linear: np.ndarray) -> np.ndarray:
    return np.where(linear <= 0.0031308, linear * 12.92, 1.055 * linear ** (1.0 / 2.4) - 0.055)


def convert_reference(pixels: np.ndarray, white: float, policy: str) -> np.ndarray:
    source = pixels.astype(np.float64)
    source[~np.isfinite(source)] = 0.0
    rgb = source[..., :3] * (WHITE_NITS / white)
    lowest = np.min(rgb, axis=2)
    negative_gamut = lowest < 0.0
    if np.any(negative_gamut):
        colors = rgb[negative_gamut]
        luminance = np.maximum(colors @ LUMA, 0.0)
        fit = luminance / (luminance - lowest[negative_gamut])
        rgb[negative_gamut] = np.maximum(0.0, luminance[:, None]
                                         + (colors - luminance[:, None]) * fit[:, None])
    if policy == "shoulder":
        peak = np.max(rgb, axis=2)
        above = peak > KNEE
        excess = peak[above] - KNEE
        room = 1.0 - KNEE
        finished = 1.0 - room * room / (room + excess)
        rgb[above] *= (finished / peak[above])[:, None]
    result = np.empty_like(source)
    result[..., :3] = encode_srgb(np.clip(rgb, 0.0, 1.0))
    result[..., 3] = np.clip(source[..., 3], 0.0, 1.0)
    return np.rint(result * 255).astype(np.uint8)


def run_native(
    runner: Path, shader: Path, work: Path, adapter: str, case: str,
    linear: np.ndarray, white: float, policy: str,
) -> tuple[np.ndarray, dict]:
    height, width, _ = linear.shape
    source = work / f"{case}.fp16"
    output = work / f"{case}.rgba"
    pixels = linear.astype("<f2")
    source.write_bytes(pixels.tobytes())
    run = subprocess.run([str(runner), str(shader), str(source), str(output), str(width), str(height),
                          str(white), policy, str(KNEE), adapter], capture_output=True, text=True,
                         timeout=40, check=False)
    if run.returncode or not run.stdout.startswith("adapter="):
        raise RuntimeError(f"D3D11 failed on {case}: {run.stdout} {run.stderr}")
    identified = run.stdout.splitlines()[0].partition("=")[2]
    raw = output.read_bytes()
    if len(raw) != width * height * 4:
        raise RuntimeError(f"Unexpected RGBA8 output size for {case}")
    gpu = np.frombuffer(raw, dtype=np.uint8).reshape(linear.shape)
    reference = convert_reference(pixels, white, policy)
    error = np.abs(gpu.astype(np.int16) - reference.astype(np.int16))
    if error.max() > 1:
        coordinate = np.unravel_index(np.argmax(error), error.shape)
        raise ValueError(f"{case} GPU/reference mismatch exceeds one code at {coordinate}")
    return gpu, {"name": case, "size": [width, height], "adapter": identified, "policy": policy,
                 "source_white_nits": white, "max_code_error": int(error.max()),
                 "differing_codes": int(np.count_nonzero(error)),
                 "rgba_sha256": hashlib.sha256(raw).hexdigest()}


def sdr_chart() -> np.ndarray:
    codes = np.arange(256, dtype=np.uint8)
    result = np.zeros((3, 256, 4), dtype=np.uint8)
    result[0, :, :3] = codes[:, None]
    result[1, :, :3] = np.column_stack((codes, np.roll(codes, 89), np.roll(codes, 153)))
    result[:2, :, 3] = 255
    result[2, :, :3] = np.column_stack((codes, 255 - codes, np.full(codes.size, 82)))
    result[2, :, 3] = codes
    return result


def unorm_to_scrgb(rgba: np.ndarray, white: float) -> np.ndarray:
    decoded = rgba.astype(np.float64) / 255.0
    decoded[..., :3] = decode_srgb(decoded[..., :3]) * (white / WHITE_NITS)
    return decoded


def highlight_chart() -> tuple[np.ndarray, list[float]]:
    levels = [0.0, 0.0005, 0.003, 0.018, 0.18, 0.5, 0.75, 1.0, 1.125, 1.25,
              1.5, 2.0, 3.75, 5.0, 12.5, 25.0, 62.5]
    canvas = np.ones((9, len(levels), 4), dtype=np.float64)
    canvas[0, :, :3] = np.asarray(levels)[:, None]
    canvas[1, :, :3] = np.asarray(levels)[:, None] * [1.0, 0.4, 0.15]
    canvas[2, :, :3] = np.asarray(levels)[:, None] * [0.1, 0.8, 1.0]
    canvas[3, :, :3] = np.asarray(levels)[:, None] * [0.8, 1.0, 0.35]
    canvas[4, :, :3] = [-0.3, 0.5, 0.25]
    canvas[5, :, :3] = [0.6, -0.12, 0.06]
    canvas[6, :, :3] = [-1.0, -0.25, -0.5]
    canvas[7, :, :] = [np.nan, np.inf, -np.inf, np.nan]
    canvas[8, :, :] = [65504, -65504, 0.125, 0.5]
    return canvas, levels


def save_preview(work: Path, actual: list[tuple[str, np.ndarray]]) -> None:
    profile = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
    images = []
    for name, array in actual:
        image = Image.fromarray(array, "RGBA").convert("RGB")
        image.save(work / f"{name}.png", icc_profile=profile)
        images.append((name, image))
    width, height = images[0][1].size
    top = 30
    preview = Image.new("RGB", (width * len(images), height + top), (26, 28, 33))
    draw = ImageDraw.Draw(preview)
    for index, (name, image) in enumerate(images):
        draw.text((index * width + 12, 8), name.replace("_", " "), fill=(243, 244, 247))
        preview.paste(image, (index * width, top))
    preview.save(work / "comparison.png", icc_profile=profile)


def proof(runner: Path, shader: Path, work: Path, adapter: str, fixture: Path | None) -> dict:
    work.mkdir(parents=True, exist_ok=True)
    cases = []

    def convert(case: str, linear: np.ndarray, white: float, policy: str) -> np.ndarray:
        graphic, evidence = run_native(runner, shader, work, adapter, case, linear, white, policy)
        cases.append(evidence)
        return graphic

    chart = sdr_chart()
    restored = {}
    for white in (80.0, 203.0, 400.0):
        output = convert(f"sdr-{int(white)}", unorm_to_scrgb(chart, white), white, "clip")
        if not np.array_equal(output, chart):
            raise ValueError(f"Known SDR codes or alpha changed at {white:g} nits")
        restored[str(int(white))] = int(output[0, 255, 0])

    wrong = convert("sdr-203-interpreted-as-80", unorm_to_scrgb(chart, 203), 80, "clip")
    if wrong[0, 118, 0] <= chart[0, 118, 0] or np.array_equal(wrong, chart):
        raise ValueError("Incorrect SDR white level should brighten the diagnostic reference")

    source, levels = highlight_chart()
    plain = convert("highlight-clipped", source, 80, "clip")
    shoulder = convert("highlight-shoulder", source, 80, "shoulder")
    stops = shoulder[0, :, 0].astype(np.int16)
    if (list(shoulder[0, 0, :3]) != [0, 0, 0] or np.any(np.diff(stops) < 0)
            or np.unique(stops[7:]).size < 6 or stops[7] >= stops[-1]
            or not np.array_equal(shoulder[:4, :7], plain[:4, :7])
            or np.any(plain[0, 7:, :3] != 255)):
        raise ValueError("HDR shoulder did not preserve low levels and ordered neutral highlights")
    if np.any(shoulder[6, :, :3]) or np.any(shoulder[7, :, :4]):
        raise ValueError("Negative or nonfinite guard generated a nonblack result")
    if not np.array_equal(shoulder[..., 3], plain[..., 3]) or shoulder[-1, -1, 3] != 128:
        raise ValueError("The transfer curve touched straight alpha")
    probe_luma = decode_srgb(shoulder[4, 0, :3] / 255) @ LUMA
    input_luma = source[4, 0, :3].astype("<f2").astype(np.float64) @ LUMA
    if abs(probe_luma - input_luma) > 0.005:
        raise ValueError("Negative-gamut fitting lost its luminance anchor")

    if fixture is not None:
        with Image.open(fixture) as image:
            game = np.array(image.convert("RGBA"))
        real_sdr = unorm_to_scrgb(game, 203)
        mixed = real_sdr.copy()
        h, w = mixed.shape[:2]
        # Synthetic headroom in the sky, leaving the source dialogue untouched.
        for index, value in enumerate([1.0, 1.25, 2.0, 3.75, 7.5, 12.5]):
            x = (index + 2) * w // 10
            mixed[h // 12:h // 6, x:x + max(1, w // 13), :3] = value * (203 / 80)
        correct = convert("reference_white_203", real_sdr, 203, "clip")
        wrong_white = convert("wrong_reference_white_80", real_sdr, 80, "clip")
        bright_clip = convert("highlight_clip", mixed, 203, "clip")
        bright_shoulder = convert("highlight_shoulder", mixed, 203, "shoulder")
        if not np.array_equal(correct, game):
            raise ValueError("Original SDR VN fixture failed its FP16 round-trip")
        save_preview(work, [("reference_white_203", correct), ("wrong_reference_white_80", wrong_white),
                            ("highlight_clip", bright_clip), ("highlight_shoulder", bright_shoulder)])

    if len({entry["adapter"] for entry in cases}) != 1:
        raise ValueError("D3D11 hardware adapter changed during parity tests")
    return {"schema": 1, "scope": "Synthetic offscreen compute. Input is supplied, linear scRGB FP16; no capture or presentation.",
            "shader_sha256": hashlib.sha256(shader.read_bytes()).hexdigest(),
            "shoulder_knee": KNEE, "sdr_white_codes": restored,
            "tone_luminance_multiple": levels, "neutral_clipped_codes": plain[0, :, 0].tolist(),
            "neutral_shoulder_codes": stops.tolist(),
            "wrong_white_sdr_118": int(wrong[0, 118, 0]),
            "negative_gamut": {"source_relative_luminance": float(input_luma),
                               "display_relative_luminance": float(probe_luma)},
            "cases": cases}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shader", type=Path,
                        default=Path(__file__).resolve().parents[2] / "src/Magpie.Core/shaders/VnScRgbToSdrCS.hlsl")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--adapter", default="default")
    parser.add_argument("--fixture", type=Path)
    args = parser.parse_args()
    try:
        result = proof(args.runner.resolve(), args.shader.resolve(), args.work.resolve(),
                       args.adapter, args.fixture)
        output = args.work / "summary.json"
        output.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(output)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
