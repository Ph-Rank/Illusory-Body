"""Compare luma-guided and ordinary chroma reconstruction on the same actual 4:2:0 packets."""

import argparse
import json
import struct
from pathlib import Path
from time import perf_counter

import numpy as np

from chroma_sampling import color_dialogue, color_metrics
from dialogue_sequence import COUNT, NATIVE, OUTPUT, run_receiver
from artwork_suite import save_contact_sheet
from fixtures import font_pair
from mobile_paths import ORIGINALS, REPO, SHADER
from run_matrix import ARTCNN_SHA256, PLACEBO_SHA256, sha256


MODES = {"bilinear": None, "guided-8": 8, "guided-20": 20}
CASE_NAMES = ("h264-bitmap-180kbps", "hevc-smooth-180kbps", "hevc-bitmap-700kbps", "h264-smooth-700kbps")


def sample_axis(size, phase):
    grid = (np.arange(size, dtype=np.float32) - phase) / 2
    left = np.floor(grid).astype(np.intp)
    fraction = grid - left
    return ((left.clip(0, size // 2 - 1), (1 - fraction).astype(np.float32)),
            ((left + 1).clip(0, size // 2 - 1), fraction.astype(np.float32)))


def sample_left_chroma(y, uv, axes, range_scale):
    rows, columns = axes
    y = y.astype(np.float32)
    # Left-sited chroma samples coincide with even luma columns and are vertically centered.
    locations = (y[::2, ::2] + y[1::2, ::2]) * np.float32(0.5)
    colors = np.zeros((*y.shape, 2), dtype=np.float32)
    normalizer = np.zeros(y.shape, dtype=np.float32)
    for row, row_weight in rows:
        for column, column_weight in columns:
            index = row[:, None], column[None, :]
            weight = row_weight[:, None] * column_weight[None, :]
            if range_scale is not None:
                delta = (locations[index] - y) / range_scale
                weight /= 1 + delta * delta
            colors += uv[index] * weight[..., None]
            normalizer += weight
    # The positive range weight leaves a nonzero denominator even at large luma steps.
    return np.rint(colors / normalizer[..., None]).astype(np.uint8)


def verify_kernel(axes, width, height):
    neutral = np.full((height // 2, width // 2, 2), (108, 174), dtype=np.uint8)
    levels = np.arange(width, dtype=np.uint8)
    luma = np.broadcast_to(levels, (height, width))
    for scale in MODES.values():
        if np.any(sample_left_chroma(luma, neutral, axes, scale) != (108, 174)):
            raise ValueError("the reconstruction changed a constant chroma field across a luma edge")
    horizontal = np.broadcast_to(levels[:width // 2][None, :, None], (height // 2, width // 2, 2))
    linear = sample_left_chroma(np.zeros_like(luma), horizontal, axes, None)
    if not np.array_equal(linear[::2, ::2], horizontal):
        raise ValueError("left-sited reconstruction shifted exact horizontal sample locations")


def reconstruct(source, target, scale):
    width, height = NATIVE
    header = struct.pack("<II", width, height)
    if source.stat().st_size != len(header) + COUNT * height * width * 3 // 2:
        raise ValueError("unexpected decoded-frame sequence length")
    with source.open("rb") as donor:
        if donor.read(len(header)) != header:
            raise ValueError("unexpected decoded-frame sequence geometry")
    frames = np.memmap(source, mode="r", offset=len(header), dtype=np.uint8, shape=(COUNT, height * 3 // 2, width))
    axes = sample_axis(height, 0.5), sample_axis(width, 0.0)
    verify_kernel(axes, width, height)
    started = perf_counter()
    with target.open("xb") as output:
        output.write(header)
        for frame in frames:
            chroma = sample_left_chroma(frame[:height], frame[height:].reshape(height // 2, width // 2, 2), axes, scale)
            output.write(frame[:height].tobytes())
            output.write(chroma[..., 0].tobytes())
            output.write(chroma[..., 1].tobytes())
    elapsed = perf_counter() - started
    reconstructed = np.memmap(target, mode="r", offset=len(header), dtype=np.uint8, shape=(COUNT, height * 3, width))
    if not np.array_equal(reconstructed[:, :height], frames[:, :height]):
        raise ValueError("reconstruction unexpectedly modified the decoded luma")
    return {"file_sha256": sha256(target), "luma_byte_identical": True, "cpu_file_and_reconstruction_ms_per_frame": elapsed * 1000 / COUNT}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--donor", type=Path, required=True, help="chroma-dialogue.json from chroma_sampling.py")
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--adapter")
    parser.add_argument("--cases", nargs="+", default=CASE_NAMES, help="donor case folder names")
    args = parser.parse_args()
    args.work = args.work.resolve()
    if args.work.parent.parent != REPO / "work" or len(set(args.cases)) != len(args.cases):
        parser.error("use distinct cases and a fresh project study path")
    args.donor = args.donor.resolve(strict=True)
    args.runner = args.runner.resolve(strict=True)
    donor = json.loads(args.donor.read_text(encoding="utf-8"))
    fonts = font_pair(None, None)
    if donor["fonts"] != [[font.name, sha256(font)] for font in fonts] or donor["artwork"] != [[art.name, sha256(art)] for art in ORIGINALS]:
        raise ValueError("the source reference material differs from the donor")
    if (donor["raster"], donor["receiver_raster"], donor["frames"]) != (list(NATIVE), list(OUTPUT), COUNT):
        raise ValueError("the expected donor sequence geometry differs")
    identity = sha256(args.runner), sha256(args.runner.with_name("libplacebo-387.dll")), sha256(SHADER)
    if identity != (donor["runner_sha256"], PLACEBO_SHA256, ARTCNN_SHA256):
        raise ValueError("use the same Vulkan renderer and pinned shader as the donor")
    cases = {f"{case['codec']}-{case['font']}-{case['base_request_kbps']}kbps": case for case in donor["cases"]}
    if unknown := set(args.cases) - cases.keys():
        parser.error(f"unknown donor cases: {', '.join(sorted(unknown))}")
    args.work.mkdir(parents=True)
    report = {"donor_sha256": sha256(args.donor), "raster": NATIVE, "receiver_raster": OUTPUT, "frames": COUNT,
              "runner_sha256": identity[0], "source_chroma_siting": "left", "range_scales_8bit_luma": MODES, "cases": []}
    for label in args.cases:
        case = cases[label]
        original, true_color = (next(row for row in case["encodings"] if row["sampling"] == sampling)
                                for sampling in ("yuv420p", "yuv444p"))
        source = args.donor.parent / label / "yuv420p" / "decoded.planes"
        if sha256(source) != original["packed_sha256"] or not true_color["match_within_3_percent"]:
            raise ValueError(f"donor packed frames or byte budget failed for {label}")
        authored = list(color_dialogue(fonts, case["font"] == "bitmap"))
        record = {"case": label, "packet_payload_bytes": original["chosen"]["payload_bytes"], "video_sha256": original["video_sha256"],
                  "real_444_payload_ratio": true_color["payload_ratio"], "raw_420_sha256": original["packed_sha256"],
                  "scores": {"native-420": original["artcnn"], "real-444": true_color["artcnn"]}, "runs": {}}
        views = {}
        for mode, scale in MODES.items():
            print(f"{label} {mode}", flush=True)
            folder = args.work / label / mode
            folder.mkdir(parents=True)
            packed = folder / "decoded-444.planes"
            prep = reconstruct(source, packed, scale)
            _, art, rendering = run_receiver(args, packed, folder / "renderer", OUTPUT, full_chroma=True, rgb24=True)
            metrics, sample_counts, preview = color_metrics(authored, art)
            if sample_counts != original["samples"]:
                raise ValueError("glyph masks do not match the donor study")
            record["scores"][mode] = metrics
            record["runs"][mode] = {"local_reconstruction": prep, "renderer": rendering}
            for stage, panel in preview.items():
                views.setdefault(stage, {"reference": panel["reference"]})[mode] = panel["current"]
        labels = {"reference": "Authored reference", "bilinear": "Bilinear", "guided-8": "Luma-guided 8", "guided-20": "Luma-guided 20"}
        save_contact_sheet(args.work / label / "guided-chroma.png", "Reconstruction from the same decoded 4:2:0 chroma",
                           list(views.items()), labels)
        report["cases"].append(record)
        (args.work / "guided-chroma.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
