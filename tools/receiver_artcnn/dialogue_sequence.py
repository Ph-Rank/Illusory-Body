"""Measure temporal CJK stability through a real H.264 clip and the Vulkan receiver effects."""

import argparse
from collections import defaultdict
from fractions import Fraction
import json
from pathlib import Path
import statistics
import struct
import subprocess

import numpy as np
from PIL import Image, ImageOps

from mobile_paths import Codec, ORIGINALS, REPO, SHADER
from run_matrix import ARTCNN_SHA256, PLACEBO_SHA256, sha256
from artwork_suite import TEXT, compose_dialogue, save_contact_sheet
from fixtures import font_pair


NATIVE = (640, 480)
AUTHOR = (1280, 960)
OUTPUT = (960, 720)
COUNT = 48
FPS = 15
THRESHOLDS = (2, 4, 8)


def luma(image):
    rgb = np.asarray(image, dtype=np.uint16)
    return ((54 * rgb[..., 0] + 183 * rgb[..., 1] + 19 * rgb[..., 2] + 128) >> 8).astype(np.uint8)


def authored_frames(fonts, bitmap):
    worlds = []
    for file in ORIGINALS:
        with Image.open(file) as raw:
            worlds.append(ImageOps.fit(raw.convert("RGB"), (1344, 1016), Image.Resampling.LANCZOS))
    for index in range(COUNT):
        x = 6 + index % 24 * 2
        y = 17 + index % 11
        view = (x, y, x + AUTHOR[0], y + AUTHOR[1])
        if index < 12:
            phase, art, text = "first-hold", worlds[0].crop(view), TEXT[0]
        elif index < 28:
            phase, art = "glyph-reveal", worlds[0].crop(view)
            count = 2 + (index - 12) * 2
            text = tuple(line[:count] for line in TEXT[1])
        elif index < 32:
            phase = "background-transition"
            art = Image.blend(worlds[0].crop(view), worlds[1].crop(view), (index - 27) / 4)
            text = TEXT[1]
        else:
            phase, art, text = "second-hold", worlds[1].crop(view), TEXT[1]
        reference, mask, panel_top, _ = compose_dialogue(art, fonts, text, bitmap)
        yield phase, reference, mask, panel_top


def encode(codec, file, authored, quality):
    ranges, spaces = codec.color
    packet_bytes = 0
    with codec.av.open(str(file), "w") as output:
        stream = output.add_stream("libx264", rate=FPS)
        stream.width, stream.height = NATIVE
        stream.pix_fmt = "yuv420p"
        context = stream.codec_context
        context.thread_count = 1
        context.colorspace = context.color_primaries = context.color_trc = context.color_range = 1
        stream.options = {"preset": "veryfast", "tune": "zerolatency", "crf": str(quality),
                          "x264-params": "colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=off:keyint=24"}
        for number, (_, picture, _, _) in enumerate(authored):
            rgb = codec.av.VideoFrame.from_image(picture.resize(NATIVE, Image.Resampling.BOX))
            yuv = codec.converter.reformat(rgb, format="yuv420p", dst_colorspace=spaces.ITU709,
                                           src_color_range=ranges.JPEG, dst_color_range=ranges.MPEG,
                                           dst_color_primaries=1, dst_color_trc=1, threads=1)
            yuv.pts, yuv.time_base = number, Fraction(1, FPS)
            for packet in stream.encode(yuv):
                packet_bytes += packet.size
                output.mux(packet)
        for packet in stream.encode():
            packet_bytes += packet.size
            output.mux(packet)
    return packet_bytes


def decoded_frames(codec, file, sequence, *, full_chroma=False):
    initials = []
    expected_format = "yuv444p" if full_chroma else "yuv420p"
    with codec.av.open(str(file)) as clip, sequence.open("xb") as raw:
        raw.write(struct.pack("<II", *NATIVE))
        for frame in clip.decode(video=0):
            if (frame.width, frame.height) != NATIVE or (frame.format.name, frame.colorspace, frame.color_range,
                                                       frame.color_primaries, frame.color_trc) != (expected_format, 1, 1, 1, 1):
                raise ValueError("decoded sequence differs from the expected BT.709 limited video")
            if full_chroma:
                y, cb, cr = (np.frombuffer(plane, dtype=np.uint8).reshape(-1, plane.line_size)[:NATIVE[1], :NATIVE[0]]
                             for plane in frame.planes)
                for plane in (y, cb, cr):
                    raw.write(plane.tobytes())
                initials.append(y.copy())
                continue
            rows = frame.to_ndarray(format="nv12")
            if rows.shape != (NATIVE[1] * 3 // 2, NATIVE[0]):
                raise ValueError("unexpected decoded NV12 plane layout")
            raw.write(rows.tobytes())
            initials.append(rows[:NATIVE[1]].copy())
    if len(initials) != COUNT:
        raise ValueError(f"expected {COUNT} genuine decoded video frames, read {len(initials)}")
    return initials


def run_receiver(args, video, target, size, *, full_chroma=False, rgb24=False):
    command = [str(args.runner), str(SHADER), str(video), str(target), *map(str, size), "--sequence"]
    if args.adapter:
        command.append(args.adapter)
    if full_chroma:
        command.append("--yuv444")
    if rgb24:
        command.append("--rgb24")
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=180)
    if result.returncode:
        raise RuntimeError(f"native Vulkan sequence failed\n{result.stderr}\n{result.stdout}")
    record = json.loads(result.stdout)
    suffix, extent = ("rgb", (COUNT, size[1], size[0], 3)) if rgb24 else ("y", (COUNT, size[1], size[0]))
    plain_file, art_file = target / f"lanczos.{suffix}", target / f"artcnn.{suffix}"
    plain = np.memmap(plain_file, mode="r", dtype=np.uint8, shape=extent)
    enhanced = np.memmap(art_file, mode="r", dtype=np.uint8, shape=extent)
    expected_passes = 8 if all(after * 10 > before * 13 for before, after in zip(NATIVE, size, strict=True)) else 0
    if record["frames"] != COUNT or record["luma_passes_per_frame"] != expected_passes:
        raise ValueError("the GPU sequence did not obey the receiver scale gate")
    if full_chroma and record.get("input_sampling") != "4:4:4":
        raise ValueError("the GPU sequence did not retain all three full-sized source planes")
    if rgb24 and record.get("output_channels") != 3:
        raise ValueError("the requested sequence did not produce RGB video")
    record["plain_sha256"] = sha256(plain_file)
    record["artcnn_sha256"] = sha256(art_file)
    if bool(record["plain_sha256"] == record["artcnn_sha256"]) == bool(expected_passes):
        raise ValueError("the two receiver sequences disagree with the expected ArtCNN activation")
    return plain, enhanced, record


def local_max(array):
    padded = np.pad(array, 1, mode="edge")
    h, w = array.shape
    return np.maximum.reduce([padded[y:y + h, x:x + w] for y in range(3) for x in range(3)])


def average(pixels, subset):
    return float(np.mean(pixels[subset])) if np.any(subset) else None


def middle_sample(current, previous, oldest):
    return current + previous + oldest - np.minimum(np.minimum(current, previous), oldest) - np.maximum(
        np.maximum(current, previous), oldest)


def score_sequence(authored, decoded_luma, plain, enhanced, *, compare_history=True):
    rows, previous, residuals, sources, enhanced_history = [], {}, [], [], []
    prior_ref = prior_glyph = None
    preview = []
    for number, (phase, picture, alpha, top) in enumerate(authored):
        base = plain[number].astype(np.int16)
        art = enhanced[number].astype(np.int16)
        reference = luma(picture.resize(OUTPUT, Image.Resampling.LANCZOS)).astype(np.int16)
        glyph = np.asarray(alpha.resize(OUTPUT, Image.Resampling.BOX)) >= 140
        panel = np.indices(glyph.shape, sparse=True)[0] >= top * OUTPUT[1] // AUTHOR[1]
        produced = {"lanczos": (base, np.zeros_like(glyph)), "artcnn": (art, np.zeros_like(glyph))}
        if compare_history:
            source = np.asarray(Image.fromarray(decoded_luma[number]).resize(OUTPUT, Image.Resampling.BILINEAR), dtype=np.int16)
            residual = art - base
            if len(residuals) == 2:
                neutral = middle_sample(residual, *residuals)
                full_neutral = middle_sample(art, *enhanced_history)
                signal = local_max(np.maximum(np.abs(source - sources[0]), np.abs(source - sources[1])))
                for threshold in THRESHOLDS:
                    eligible = (signal <= threshold) & panel
                    produced[f"residual-median-{threshold}"] = (np.clip(base + np.where(eligible, neutral, residual), 0, 255), eligible)
                    produced[f"frame-median-{threshold}"] = (np.where(eligible, full_neutral, art), eligible)
                produced["frame-median-unguarded"] = (np.where(panel, full_neutral, art), np.broadcast_to(panel, glyph.shape))
            else:
                baseline = produced["artcnn"]
                for threshold in THRESHOLDS:
                    produced[f"residual-median-{threshold}"] = baseline
                    produced[f"frame-median-{threshold}"] = baseline
                produced["frame-median-unguarded"] = baseline
            residuals, sources = (residuals + [residual])[-2:], (sources + [source])[-2:]
            enhanced_history = (enhanced_history + [art])[-2:]

        static = None if prior_ref is None else glyph & prior_glyph & (np.abs(reference - prior_ref) <= 1)
        changed = None if prior_glyph is None else local_max(glyph ^ prior_glyph) & panel
        for method, (current, eligible) in produced.items():
            error = current - reference
            score = {"frame": number, "phase": phase, "method": method, "glyph_pixels": int(np.count_nonzero(glyph)),
                     "glyph_mae": average(np.abs(error), glyph),
                     "fresh_glyph_error": average(np.abs(error), changed) if changed is not None else None,
                     "eligible_glyph_percent": 100 * (average(eligible, glyph) or 0.0),
                     "stable_glyph_pixels": int(np.count_nonzero(static)) if static is not None else 0}
            score["stable_flicker"] = average(np.abs(error - previous[method]), static) if static is not None else None
            rows.append(score)
            previous[method] = error
        if number in (10, 16, 29, 44):
            region = slice(top * OUTPUT[1] // AUTHOR[1], -20), slice(24, 492)
            images = {"reference": Image.fromarray(reference[region].astype(np.uint8)).convert("RGB")}
            images.update({method: Image.fromarray(value[0][region].astype(np.uint8)).convert("RGB")
                           for method, value in produced.items()
                           if method in ("lanczos", "artcnn", "frame-median-4", "frame-median-unguarded")})
            preview.append((f"Frame {number} | {phase}", images))
        prior_ref, prior_glyph = reference, glyph
    return rows, preview


def summarize(rows):
    grouped = defaultdict(list)
    for row in rows:
        grouped[row["phase"], row["method"]].append(row)
    result = []
    for (phase, method), group in grouped.items():
        averages = {}
        for label in ("glyph_mae", "stable_flicker", "fresh_glyph_error", "eligible_glyph_percent"):
            measured = [row[label] for row in group if row[label] is not None]
            averages[label] = statistics.mean(measured) if measured else None
        result.append({"phase": phase, "method": method, **averages})
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--runner", required=True, type=Path)
    parser.add_argument("--pyav", required=True, type=Path)
    parser.add_argument("--adapter")
    parser.add_argument("--crfs", type=int, nargs="+", choices=range(24, 43), default=(30, 38))
    parser.add_argument("--font", choices=("smooth", "bitmap", "both"), default="both")
    parser.add_argument("--test-gate", action="store_true", help="Replay the first clip below the ArtCNN threshold")
    args = parser.parse_args()
    args.work = args.work.resolve()
    if args.work.parent.parent != REPO / "work":
        parser.error("choose one fresh report directory under E:/VN-Upscaler/work/<study>")
    if len(set(args.crfs)) != len(args.crfs):
        parser.error("give each CRF only once")
    args.runner = args.runner.resolve(strict=True)
    if sha256(args.runner.with_name("libplacebo-387.dll")) != PLACEBO_SHA256 or sha256(SHADER) != ARTCNN_SHA256:
        raise ValueError("the receiver or original ArtCNN build does not match the pinned files")
    args.work.mkdir(parents=True)
    codec = Codec(args.pyav.resolve(strict=True))
    fonts = font_pair(None, None)
    report = {"source_size": NATIVE, "receiver_size": OUTPUT, "fps": FPS, "frames": COUNT,
              "authored_assets": [(source.name, sha256(source)) for source in ORIGINALS],
              "fonts": [(source.name, sha256(source)) for source in fonts], "runner_sha256": sha256(args.runner),
              "artcnn_sha256": ARTCNN_SHA256, "libplacebo_sha256": PLACEBO_SHA256, "pyav_version": codec.av.__version__,
              "cases": []}
    modes = ("smooth", "bitmap") if args.font == "both" else (args.font,)
    for mode in modes:
        authored = list(authored_frames(fonts, mode == "bitmap"))
        for quality in args.crfs:
            case = args.work / f"{mode}-crf-{quality}"
            case.mkdir()
            print(case.name, flush=True)
            video, raw = case / "timeline.mp4", case / "timeline.nv12"
            payload = encode(codec, video, authored, quality)
            decoded = decoded_frames(codec, video, raw)
            plain, art, renderer = run_receiver(args, raw, case / "renderer", OUTPUT)
            rows, preview = score_sequence(authored, decoded, plain, art)
            if args.test_gate and not report["cases"]:
                _, _, report["gate_control"] = run_receiver(args, raw, case / "below-art-gate", (720, 540))
            labels = {"reference": "Authored reference", "lanczos": "Receiver Lanczos", "artcnn": "Receiver ArtCNN",
                      "frame-median-4": "Motion-guarded history", "frame-median-unguarded": "Unconditional history"}
            save_contact_sheet(case / "dialogue-preview.png", "Dialogue during a camera pan, text reveal and scene change", preview, labels)
            report["cases"].append({"font": mode, "crf": quality, "encoded_payload_bytes": payload,
                                    "video_sha256": sha256(video), "nv12_sha256": sha256(raw), "renderer": renderer,
                                    "stages": summarize(rows), "frames": rows})
            (args.work / "dialogue-sequence.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
