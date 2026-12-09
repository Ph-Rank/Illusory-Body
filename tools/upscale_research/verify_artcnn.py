"""Verify the pinned ArtCNN port against a planar NumPy convolution oracle."""

import argparse
import json
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image

from convert_artcnn import MODELS, Model, load_model, render_hlsl
from effectlab import render, sha256, stage_effect


REC709 = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)


def conv(weights: np.ndarray, biases: np.ndarray, feature: np.ndarray) -> np.ndarray:
    height, width, _ = feature.shape
    halo = np.pad(feature, ((1, 1), (1, 1), (0, 0)))
    output = np.broadcast_to(biases, (height, width, biases.size)).copy()
    for y in range(3):
        for x in range(3):
            output += halo[y:y + height, x:x + width] @ weights[y, x]
    return output


def bilinear(rgb: np.ndarray) -> np.ndarray:
    h, w = rgb.shape[:2]
    x = (np.arange(w * 2, dtype=np.float32) + 0.5) * 0.5 - 0.5
    y = (np.arange(h * 2, dtype=np.float32) + 0.5) * 0.5 - 0.5
    xx, yy = np.floor(x).astype(int), np.floor(y).astype(int)
    qx, qy = (x - xx).astype(np.float32), (y - yy).astype(np.float32)
    left = rgb[:, np.clip(xx, 0, w - 1), :]
    right = rgb[:, np.clip(xx + 1, 0, w - 1), :]
    columns = left + (right - left) * qx[None, :, None]
    top = columns[np.clip(yy, 0, h - 1), :, :]
    bottom = columns[np.clip(yy + 1, 0, h - 1), :, :]
    return top + (bottom - top) * qy[:, None, None]


def infer(model: Model, capture: np.ndarray) -> np.ndarray:
    rgb = capture.astype(np.float32) / 255.0
    height, width = rgb.shape[:2]
    feature = (rgb @ REC709)[..., None]
    skip = None
    for index, layer in enumerate(model.layers):
        input_channels = 1 if index == 0 else model.groups * 4
        output_channels = len(layer.biases) * 4
        weights = np.zeros((3, 3, input_channels, output_channels), dtype=np.float32)
        biases = np.fromstring(",".join(layer.biases), dtype=np.float32, sep=",")
        group_width = 1 if index == 0 else 4
        for output, group, x, y, values in layer.terms:
            mat = np.fromstring(values, dtype=np.float32, sep=",").reshape(group_width, 4)
            weights[y, x, group * group_width:(group + 1) * group_width,
                    output * 4:output * 4 + 4] = mat
        if index == 6:
            feature = feature + skip
        feature = conv(weights, biases, feature)
        if 1 <= index <= 4:
            feature = np.maximum(feature, 0)
        feature = feature.astype(np.float16).astype(np.float32)
        if index == 0:
            skip = feature

    predicted = feature.reshape(height, width, 2, 2).transpose(0, 2, 1, 3).reshape(height * 2, width * 2)
    original = bilinear(rgb)
    corrected = original + (np.clip(predicted, 0, 1) - original @ REC709)[..., None]
    return np.rint(np.clip(corrected, 0, 1) * 255).astype(np.uint8)


def cases() -> dict:
    rng = np.random.default_rng(10377)
    gray = rng.integers(12, 231, (21, 29), dtype=np.uint8)
    rgb = rng.integers(8, 249, (37, 31, 3), dtype=np.uint8)
    edges = np.full((7, 9, 3), 192, dtype=np.uint8)
    edges[:3, :2, :] = [7, 214, 38]
    edges[-2:, -2:] = [252, 28, 118]
    return {"odd-gray": np.repeat(gray[..., None], 3, axis=2), "odd-color": rgb, "edge-padding": edges}


def verify(model: Model, shader: Path, runner: Path, work: Path, repo: Path) -> dict:
    if shader.read_text(encoding="utf-8") != render_hlsl(model):
        raise ValueError("Shader differs from the reproducible pinned conversion")
    work.mkdir(parents=True, exist_ok=False)
    stage = work / "compiler"
    copied = stage_effect(stage, shader, repo / "src/Effects")
    results = []
    for label, source in cases().items():
        input_path = work / f"{label}.png"
        output_path = work / f"{label}-gpu.png"
        Image.fromarray(source).save(input_path)
        size = (source.shape[1] * 2, source.shape[0] * 2)
        execution = render(runner, stage, input_path, output_path, size, "fp32")
        with Image.open(output_path) as image:
            actual = np.array(image.convert("RGBA"))
        expected = infer(model, source)
        if actual.shape != (*expected.shape[:2], 4) or np.any(actual[..., 3] != 255):
            raise ValueError("Incorrect GPU output shape or alpha")
        differences = np.abs(actual[..., :3].astype(np.int16) - expected.astype(np.int16))
        if differences.max() > 1:
            p = np.unravel_index(np.argmax(differences), differences.shape)
            raise ValueError(f"{label} exceeded one GPU/CPU code at {p}, got {differences[p]}")
        Image.fromarray(expected).save(work / f"{label}-oracle.png")
        results.append({"case": label, "size": size, "max_code_difference": int(differences.max()),
                        "different_codes": int(np.count_nonzero(differences)), "execution": execution})
    return {"model": model.name, "glsl_sha256": model.sha256, "effect": copied,
            "runner_sha256": sha256(runner), "results": results}


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", choices=MODELS, required=True)
    for name in ("shader", "glsl", "runner", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    args = parser.parse_args()
    try:
        report = verify(load_model(args.glsl, args.model), args.shader.resolve(), args.runner.resolve(),
                        args.work.resolve(), root)
        output = args.work / "port-parity.json"
        output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(output)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
