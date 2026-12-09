"""Compare actual native B-key border suggestions with conservative fixture-only hints."""

import argparse
from fractions import Fraction
from io import BytesIO
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

import numpy as np
from PIL import Image, ImageDraw


def artwork(width, height, seed=2026):
    x = np.linspace(0, 1, width, dtype=np.float32)[None, :]
    y = np.linspace(0, 1, height, dtype=np.float32)[:, None]
    wave = np.cos((x * 1.7 + y) * 14)
    layers = [65 + 105 * x + 38 * y + 14 * wave, 78 + 98 * y + 18 * wave, 102 + 87 * x + 27 * y + 15 * wave]
    image = Image.fromarray(np.rint(np.stack(layers, axis=2)).astype(np.uint8))
    draw = ImageDraw.Draw(image)
    rng = np.random.default_rng(seed)
    for index in range(34):
        left = int(rng.integers(0, width))
        top = int(rng.integers(0, height))
        size = int(rng.integers(9, 47))
        color = ((133, 198, 223), (213, 145, 86), (69, 107, 148))[index % 3]
        draw.polygon(((left, top), (left + size, top + size // 2), (left + size // 3, top + size)), fill=color)
    return np.asarray(image).copy()


def framed(width, height, rect, level=0):
    x0, y0, x1, y1 = rect
    frame = np.full((height, width, 3), level, dtype=np.uint8)
    frame[y0:y1, x0:x1] = artwork(x1 - x0, y1 - y0)
    return frame


def make_cases():
    standard = (128, 0, 640, 384)
    asymmetric = (64, 0, 576, 384)
    ultrawide = (128, 0, 768, 360)
    nested = (16, 8, 528, 392)
    sdr = framed(768, 384, standard)
    raised = framed(768, 384, standard, 17)
    jitter = raised.copy()
    rng = np.random.default_rng(383)
    for region in (jitter[:, :128], jitter[:, 640:]):
        region += rng.integers(0, 3, size=(*region.shape[:2], 1), dtype=np.uint8)
    textured = sdr.copy()
    for part in (textured[:, :128], textured[:, 640:]):
        yy, xx = np.indices(part.shape[:2])
        signal = ((xx // 2 + yy // 5) % 7) * 2
        part[:] = signal[..., None]
    tiny_texture = sdr.copy()
    for part in (tiny_texture[:, :128], tiny_texture[:, 640:]):
        yy, xx = np.indices(part.shape[:2])
        part[:] = ((xx + yy) % 3 + 4)[..., None]
    fade = np.rint(sdr.astype(np.float32) * .085).astype(np.uint8)
    faint_ui = fade.copy()
    faint_ui[153:189, 339:402] = (208, 211, 213)
    soft_edge = sdr.copy()
    for step in range(16):
        value = (step + 1) / 17
        soft_edge[:, standard[0] + step] = np.rint(sdr[:, standard[0] + step] * value)
        soft_edge[:, standard[2] - step - 1] = np.rint(sdr[:, standard[2] - step - 1] * value)
    dirty_border = raised.copy()
    dirty_border[153, 29] = (212, 224, 218)
    subtitle = sdr.copy()
    subtitle[237:252, 45:91] = (152, 169, 214)
    raw = artwork(896, 360)
    tint = np.maximum(5, np.minimum(15, sdr[:, :128].astype(np.int16) + 7))
    colored = sdr.copy()
    colored[:, :128] = tint + np.array([0, 2, 4])
    colored[:, 640:] = (7, 9, 11)
    return (
        ("center-black", sdr, standard, (4, 3), "exact centered border"),
        ("center-raised", raised, standard, (4, 3), "uniform gray-black level 17"),
        ("raised-small-jitter", jitter, standard, (4, 3), "tiny decoded-level instability without strong individual pixels"),
        ("asymmetric", framed(768, 384, asymmetric), asymmetric, (4, 3), "two asymmetric sides"),
        ("one-sided", framed(768, 384, (0, 0, 512, 384), 17), (0, 0, 512, 384), (4, 3), "one surviving outer bar"),
        ("ultrawide-pillarbox", framed(896, 360, ultrawide), ultrawide, (16, 9), "centered 16:9 in an ultrawide view"),
        ("nested-asymmetric", framed(560, 420, nested, 17), nested, (4, 3), "both axes with outer asymmetry"),
        ("ultrawide-full-art", raw, None, (112, 45), "whole ultrawide source remains visible"),
        ("fade-true-bars", fade, None, (4, 3), "too dark to safely infer bars in the current frame"),
        ("fade-with-sparse-ui", faint_ui, None, (4, 3), "isolated highlight inside fade is insufficient"),
        ("solid-black-frame", np.zeros_like(sdr), None, (4, 3), "no visible content"),
        ("soft-vignette", soft_edge, None, (4, 3), "actual detail merges into a dark gradient"),
        ("intentional-dark-texture", textured, None, (4, 3), "repeat texture deliberately preserved at values 0 to 12"),
        ("subtle-dark-texture", tiny_texture, None, (4, 3), "dark decorative detail is numerically similar to decoded low-level noise"),
        ("intentional-tinted-margins", colored, None, (4, 3), "dark chromatic artwork deliberately preserved"),
        ("intentional-black-frame", sdr.copy(), None, (4, 3), "bytes identical to a real border with the same content ratio"),
        ("border-bright-icon", dirty_border, None, (4, 3), "single bright pixel may be part of the actual work"),
        ("border-glyph-strip", subtitle, None, (4, 3), "content crosses a possible crop boundary"),
    )


def matrix_yuv(frame, av):
    from av.video.reformatter import ColorRange, Colorspace, VideoReformatter

    converter = VideoReformatter()
    height, width = frame.shape[:2]
    container = BytesIO()
    rgb = av.VideoFrame.from_image(Image.fromarray(frame))
    yuv = converter.reformat(rgb, format="yuv420p", dst_colorspace=Colorspace.ITU709,
                             src_color_range=ColorRange.JPEG, dst_color_range=ColorRange.MPEG, threads=1)
    with av.open(container, "w", format="mp4") as m:
        track = m.add_stream("libx264", rate=30)
        track.width = width
        track.height = height
        track.pix_fmt = "yuv420p"
        track.codec_context.thread_count = 1
        track.codec_context.colorspace = 1
        track.codec_context.color_range = 1
        track.codec_context.color_primaries = 1
        track.codec_context.color_trc = 1
        track.options = {"preset": "veryfast", "tune": "zerolatency", "crf": "34",
                         "x264-params": "colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=off"}
        yuv.pts = 0
        yuv.time_base = Fraction(1, 30)
        for packet in track.encode(yuv):
            m.mux(packet)
        for packet in track.encode():
            m.mux(packet)
    payload = container.getvalue()
    with av.open(BytesIO(payload)) as m:
        frame = next(m.decode(video=0))
        if (frame.colorspace, frame.color_range, frame.format.name) != (1, 1, "yuv420p"):
            raise RuntimeError("The actual median-level experiment requires limited-range BT.709 YUV420")
        converted = converter.reformat(frame, format="rgb24", src_colorspace=Colorspace.ITU709,
                                       src_color_range=ColorRange.MPEG, dst_color_range=ColorRange.JPEG, threads=1).to_image()
        return np.asarray(converted).copy(), payload


def write_bgra(frame, path):
    height, width = frame.shape[:2]
    bgra = np.full((height, width, 4), 255, dtype=np.uint8)
    bgra[..., :3] = frame[..., ::-1]
    path.write_bytes(struct.pack("<II", width, height) + bgra.tobytes())


def axis_bands(pixels):
    extent, length, _ = pixels.shape
    min_band = max(4, extent // 96)
    limit = extent * 3 // 8
    measured = []
    for side in (pixels, pixels[::-1]):
        outer = side[:3]
        level = float(np.median(outer))
        peaks = np.max(side, axis=2)
        color_span = peaks - np.min(side, axis=2)
        matches = ((abs(side.astype(np.float32) - level) <= 4).all(axis=(1, 2))
                   & (color_span <= 3).all(axis=1) & (peaks < 25).all(axis=1))
        broken = np.flatnonzero(~matches[:limit])
        border = int(broken[0]) if broken.size else limit
        if level > 21 or border < min_band or border >= limit:
            measured.append(0)
            continue
        start, stop = length // 4, length - length // 4
        transition = peaks[border:border + 3, start:stop]
        high_enough = np.mean(transition >= max(36, level + 20), axis=1)
        if np.min(high_enough) < .54:
            measured.append(0)
            continue
        measured.append(border)
    return measured


def guarded_hint(frame, aspect=None):
    height, width = frame.shape[:2]
    x0, x_right = axis_bands(frame.transpose(1, 0, 2))
    y0, y_bottom = axis_bands(frame)
    has_trusted_aspect = aspect is not None
    if not has_trusted_aspect:
        if min(x0, x_right) == 0 or abs(x0 - x_right) > max(2, width // 100):
            x0 = x_right = 0
        if min(y0, y_bottom) == 0 or abs(y0 - y_bottom) > max(2, height // 100):
            y0 = y_bottom = 0
    if x0 == x_right == y0 == y_bottom == 0:
        return None
    x1, y1 = width - x_right, height - y_bottom
    if has_trusted_aspect:
        ratio_width, ratio_height = aspect
        if (x1 - x0) * ratio_height != (y1 - y0) * ratio_width:
            return None
    region = frame[y0:y1, x0:x1]
    if np.mean(np.max(region[::16, ::16], axis=2) >= 36) < .29:
        return None
    return [x0, y0, x1, y1]


def status(value, expected):
    if value == expected:
        return "exact"
    return "unexpected-crop" if expected is None else "missed"


def evaluate(args, cases):
    results = []
    for name, frame, expected, aspect, note in cases:
        height, width = frame.shape[:2]
        input_path = args.work / f"{name}.bgra"
        write_bgra(frame, input_path)
        Image.fromarray(frame).save(args.work / f"{name}.png")
        process = subprocess.run([str(args.native), str(input_path)], capture_output=True, text=True, timeout=15, check=True)
        expected = list(expected) if expected is not None else None
        verdicts = {"actual_native": json.loads(process.stdout),
                    "guarded_geometry_only": guarded_hint(frame),
                    "guarded_with_aspect": guarded_hint(frame, aspect)}
        records = {key: {"rect": outcome, "status": status(outcome, expected)} for key, outcome in verdicts.items()}
        results.append({"case": name, "note": note, "width": width, "height": height, "expected": expected, "provided_aspect": aspect,
                        "frame_bgra_sha256": hashlib.sha256(input_path.read_bytes()).hexdigest(), "methods": records})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--native", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--pyav", type=Path)
    args = parser.parse_args()
    args.native = args.native.resolve(strict=True)
    args.work.mkdir(parents=True)
    cases = list(make_cases())
    codec = None
    if args.pyav:
        sys.path.insert(0, str(args.pyav.resolve(strict=True)))
        import av

        _, rgb, rect, aspect, _ = cases[1]
        frame, mp4 = matrix_yuv(rgb, av)
        (args.work / "known-raised-black.mp4").write_bytes(mp4)
        codes = np.unique(frame[:, :rect[0] - 8])
        codec = {"source_border_rgb": 17, "coded_clip_sha256": hashlib.sha256(mp4).hexdigest(),
                 "decoded_left_outer_code_min": int(codes.min()), "decoded_left_outer_code_max": int(codes.max()),
                 "decoded_left_transition": [{"x": x, "min": int(frame[:, x].min()), "max": int(frame[:, x].max()),
                                              "max_channel_spread": int(np.ptp(frame[:, x], axis=1).max())}
                                             for x in range(rect[0] - 3, rect[0] + 2)],
                 "pyav_version": av.__version__, "color": "limited BT.709 yuv420p libx264 CRF34"}
        cases.append(("raised-h264", frame, rect, aspect, "decoded captured RGB, same expected rectangle"))
    result = {"schema": 1, "native_sha256": hashlib.sha256(args.native.read_bytes()).hexdigest(),
              "decode_control": codec, "cases": evaluate(args, cases)}
    out = args.work / "border-matrix.json"
    out.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
