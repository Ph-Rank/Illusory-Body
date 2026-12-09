"""Compare where to upscale when a PC stream is viewed on a smaller client canvas."""

import argparse
from collections import defaultdict
from fractions import Fraction
import json
from pathlib import Path
import statistics
import sys

import numpy as np
from PIL import Image, ImageOps

from run_matrix import (
    ARTCNN_SHA256, LUMA, PLACEBO_SHA256, render as render_receiver, sha256, write_nv12,
)
from artwork_metrics import measure, reference_probes
from artwork_suite import TEXT, compose_dialogue, save_contact_sheet
from effectlab import render as render_host, stage_effect
from fixtures import font_pair


REPO = Path(__file__).resolve().parents[2]
SHADER = REPO / "work/upscale-candidates-v1/artcnn/GLSL/ArtCNN_C4F16.glsl"
ART = REPO / "work/vn-cg-assets"
ORIGINALS = (ART / "rain-platform-4x3.png", ART / "harbor-reading-room-16x9.png")
SOURCE_DIMENSIONS = ((640, 480), (1280, 720))
CANVASES = ((1280, 720), (960, 540), (800, 600))
PATHS = {
    "receiver-lanczos": ("original", "lanczos"),
    "receiver-artcnn": ("original", "artcnn"),
    "host-full": ("large", "lanczos"),
    "host-prefilter": ("prefilter", "lanczos"),
    "dual": ("prefilter", "artcnn"),
    "baked-ordinary": ("baked", "lanczos"),
    "baked-artcnn-request": ("baked", "artcnn"),
}


def canvas_size(size):
    return f"{size[0]}x{size[1]}"


def fit(content, canvas):
    width, height = canvas
    scale = min(Fraction(width, content[0]), Fraction(height, content[1]))
    out_w, out_h = (int(axis * scale + Fraction(1, 2)) for axis in content)
    x, y = (width - out_w) // 2, (height - out_h) // 2
    return x, y, x + out_w, y + out_h


def area(rect):
    return (rect[2] - rect[0], rect[3] - rect[1])


def transition_rect(inside, storage, output):
    height = output[3] - output[1]
    width = output[2] - output[0]
    return tuple(
        output[i % 2] + int(Fraction(edge * (width, height)[i % 2], storage[i % 2]) + Fraction(1, 2))
        for i, edge in enumerate(inside)
    )


class Codec:
    def __init__(self, location):
        sys.path.insert(0, str(location))
        import av
        from av.video.reformatter import ColorRange, Colorspace, VideoReformatter
        self.av = av
        self.converter = VideoReformatter()
        self.color = (ColorRange, Colorspace)

    def encode(self, image, file, quality, repeat):
        ranges, spaces = self.color
        yuv = self.converter.reformat(self.av.VideoFrame.from_image(image), format="yuv420p",
                                      dst_colorspace=spaces.ITU709, src_color_range=ranges.JPEG,
                                      dst_color_range=ranges.MPEG, dst_color_primaries=1, dst_color_trc=1, threads=1)
        count_bytes = 0
        with self.av.open(str(file), "w") as output:
            stream = output.add_stream("libx264", rate=15)
            stream.width, stream.height = image.size
            stream.pix_fmt = "yuv420p"
            context = stream.codec_context
            context.thread_count = 1
            context.colorspace = context.color_primaries = context.color_trc = context.color_range = 1
            stream.options = {
                "preset": "veryfast", "tune": "zerolatency", "crf": str(quality),
                "x264-params": "colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=off",
            }
            for index in range(repeat):
                yuv.pts = index
                yuv.time_base = Fraction(1, 15)
                for packet in stream.encode(yuv):
                    count_bytes += packet.size
                    output.mux(packet)
            for packet in stream.encode():
                count_bytes += packet.size
                output.mux(packet)
        return count_bytes

    def decode(self, file, expected_size, repeat):
        with self.av.open(str(file)) as clip:
            frames = list(clip.decode(video=0))
        if len(frames) != repeat:
            raise ValueError(f"Unexpected frame count in {file.name}: {len(frames)}")
        frame = frames[repeat // 2]
        if (frame.width, frame.height) != expected_size or (frame.format.name, frame.colorspace, frame.color_range,
                                                           frame.color_primaries, frame.color_trc) != ("yuv420p", 1, 1, 1, 1):
            raise ValueError(f"Expected exact raster and limited BT.709 YUV values from {file.name}")
        return frame


def calibrate(codec, image, out, target, repeat, initial):
    trials = {}

    def evaluate(crf):
        if crf not in trials:
            path = out / f"crf-{crf}.mp4"
            trials[crf] = codec.encode(image, path, crf, repeat), path
        return trials[crf][0]

    evaluate(initial)
    lo, hi = 17, 48
    while lo <= hi:
        crf = (lo + hi) // 2
        value = evaluate(crf)
        if value > target:
            lo = crf + 1
        elif value < target:
            hi = crf - 1
        else:
            break
    adjacent = sorted(trials, key=lambda crf: (abs(trials[crf][0] - target), crf))[0]
    for candidate in (adjacent - 1, adjacent + 1):
        if 17 <= candidate <= 48:
            evaluate(candidate)
    choice = min(trials, key=lambda crf: (abs(trials[crf][0] - target), crf))
    return choice, trials[choice][1], trials[choice][0], {key: value for key, (value, _) in sorted(trials.items())}


def prepare(args, scene_id, image_file, native, bitmap, host_scratch, root):
    root.mkdir()
    reference_size = native[0] * 2, native[1] * 2
    with Image.open(image_file) as image:
        background = ImageOps.fit(image.convert("RGB"), reference_size, Image.Resampling.LANCZOS)
    fonts = font_pair(args.zh_font, args.ja_font)
    reference, mask, top, lines = compose_dialogue(background, fonts, TEXT[scene_id], bitmap)
    reference.save(root / "original-reference.png")
    mask.save(root / "author-glyph-mask.png")
    source = reference.resize(native, Image.Resampling.BOX)
    source_path = root / "original.png"
    source.save(source_path)
    large_path = root / "host-cunny.png"
    host = render_host(args.host, host_scratch, source_path, large_path, reference_size, "native")
    with Image.open(large_path) as file:
        large = file.convert("RGB")
    prefilter = large.resize(native, Image.Resampling.LANCZOS)
    prefilter.save(root / "host-prefilter.png")
    streams = {"original": source, "large": large, "prefilter": prefilter}
    placements = {key: (0, 0, image.width, image.height) for key, image in streams.items()}
    if native == SOURCE_DIMENSIONS[0]:
        burned_canvas = Image.new("RGB", (1280, 720))
        content = fit(native, burned_canvas.size)
        burned_canvas.paste(source.resize(area(content), Image.Resampling.LANCZOS), content[:2])
        burned_canvas.save(root / "baked.png")
        streams["baked"] = burned_canvas
        placements["baked"] = content
    source_info = {"asset": str(image_file), "asset_sha256": sha256(image_file), "native": native, "bitmap": bitmap,
                   "reference": str(root / "original-reference.png"), "reference_sha256": sha256(root / "original-reference.png"),
                   "font_files": {font.name: sha256(font) for font in fonts}, "glyphs": lines, "host": host}
    return reference, mask, top, streams, placements, source_info


def score_image(output, active_rect, image, alpha, panel_top, overlay_rect):
    actual = output.crop(active_rect).convert("RGB")
    size = actual.size
    ref = image.resize(size, Image.Resampling.LANCZOS)
    target = alpha.resize(size, Image.Resampling.BOX)
    luma = np.asarray(ref, dtype=np.float32) @ LUMA
    probes = reference_probes(luma, round(panel_top * size[1] / image.height), target)
    x0 = max(0, overlay_rect[0] - active_rect[0] - 5)
    x1 = min(size[0], overlay_rect[2] - active_rect[0] + 5)
    y0 = max(0, overlay_rect[1] - active_rect[1] - 5)
    y1 = min(size[1], overlay_rect[3] - active_rect[1] + 5)
    if x0 < x1 and y0 < y1:
        for field in (probes.keep_art, probes.edges, probes.texture, probes.glyph, probes.halo):
            field[y0:y1, x0:x1] = False
    rgb = np.asarray(actual, dtype=np.float32) @ LUMA
    if x0 < x1 and y0 < y1:
        rgb[y0:y1, x0:x1] = luma[y0:y1, x0:x1]
    return measure(rgb, probes), actual.crop(probes.text_crop), ref.crop(probes.text_crop)


def sampling_bars(output, active, encoded, overlay):
    if active == encoded:
        return None
    luma = np.asarray(output.convert("RGB"), dtype=np.float32) @ LUMA
    # Ignore the resampling transition and the independently drawn test overlay.
    inside = np.zeros(luma.shape, dtype=np.bool_)
    inside[encoded[1]:encoded[3], encoded[0]:encoded[2]] = True
    inside[active[1] - 5:active[3] + 5, active[0] - 5:active[2] + 5] = False
    inside[overlay[1] - 3:overlay[3] + 3, overlay[0] - 3:overlay[2] + 3] = False
    samples = luma[inside]
    return None if not samples.size else {"count": int(samples.size), "p95_luma": float(np.quantile(samples, 0.95))}


def run_scene(args, codec, scene, reference, mask, top, streams, placement, root):
    renders, media, rows, sheet = [], [], [], []
    original = root / "original-encode"
    original.mkdir()
    baseline = original / f"crf-{args.crf}.mp4"
    baseline_bytes = codec.encode(streams["original"], baseline, args.crf, args.frames)
    artifacts = {}
    for mode, image in streams.items():
        directory = root / mode
        directory.mkdir()
        if mode == "original":
            quality, clip, payload, trials = args.crf, baseline, baseline_bytes, {args.crf: baseline_bytes}
        elif args.match_payload:
            quality, clip, payload, trials = calibrate(codec, image, directory, baseline_bytes, args.frames, args.crf)
        else:
            quality, clip, trials = args.crf, directory / f"crf-{args.crf}.mp4", {}
            payload = codec.encode(image, clip, quality, args.frames)
        selected = codec.decode(clip, image.size, args.frames)
        nv12 = directory / "decoded.nv12"
        write_nv12(selected, nv12, image.size)
        item = {"scene": scene, "mode": mode, "raster": image.size, "crf": quality, "clip": str(clip),
                "clip_sha256": sha256(clip), "payload_bytes": payload, "base_payload_bytes": baseline_bytes,
                "payload_ratio": payload / baseline_bytes, "crf_trials": trials,
                "nv12_sha256": sha256(nv12), "source_placement": placement[mode]}
        media.append(item)
        artifacts[mode] = directory, nv12, item
    for display in args.canvases:
        thumbs = {}
        for mode, image in streams.items():
            directory, nv12, encoded_meta = artifacts[mode]
            fitted = fit(image.size, display)
            folder = directory / canvas_size(display)
            result = render_receiver(args, nv12, folder, area(fitted))
            encoded = tuple(result["video_rect"])
            lay = transition_rect(placement[mode], image.size, encoded)
            renders.append({"scene": scene, "display": display, "mode": mode, **result})
            for route, (expected_mode, method) in PATHS.items():
                if expected_mode != mode:
                    continue
                raw = folder / f"{method}.rgba"
                output = Image.frombytes("RGBA", tuple(result["storage"]), raw.read_bytes())
                metric, glyph, clean = score_image(output, lay, reference, mask, top, result["overlay_rect"])
                adjusted = result["luma_passes"] if method == "artcnn" else 0
                if result["input"][0] * result["input"][1] > 921600 and adjusted:
                    raise RuntimeError("the planned mobile canvas invoked ArtCNN outside the actual receiver limit")
                rows.append({"scene": scene, "display": display, "route": route, "codec": mode, "crf": encoded_meta["crf"],
                             "payload_ratio": encoded_meta["payload_ratio"], "encoded_px": image.size,
                             "fitted_rect": fitted, "active_extent": area(lay), "luma_passes": adjusted,
                             "baked_bars": sampling_bars(output, lay, encoded, result["overlay_rect"]),
                             "output_rgba_sha256": sha256(raw), "metrics": metric})
                if display == CANVASES[0] and route in ("receiver-lanczos", "receiver-artcnn", "host-full", "dual"):
                    thumbs.setdefault("reference", clean)
                    thumbs[route] = glyph
        if thumbs:
            sheet.append((f"{scene} {canvas_size(display)}", thumbs))
    return media, renders, rows, sheet


def summarize(rows):
    groups = defaultdict(list)
    for row in rows:
        native = "640x480" if "640x480" in row["scene"] else "1280x720"
        font = "bitmap" if row["scene"].endswith("bitmap") else "smooth"
        groups[native, font, tuple(row["display"]), row["route"]].append(row)
    output = []
    for (native, font, display, route), items in sorted(groups.items()):
        first = items[0]
        output.append({
            "native": native, "font": font, "display": canvas_size(display), "route": route, "scenes": len(items),
            "active_extent": first["active_extent"], "luma_passes": first["luma_passes"],
            "glyph_mae": statistics.mean(row["metrics"]["glyph"]["luma_mae"] for row in items),
            "bright_halo": statistics.mean(row["metrics"]["glyph"]["halo_bright_error"] for row in items),
            "dark_halo": statistics.mean(row["metrics"]["glyph"]["halo_dark_error"] for row in items),
            "art_mae": statistics.mean(row["metrics"]["artwork"]["luma_mae"] for row in items),
            "payload_ratio": statistics.mean(row["payload_ratio"] for row in items),
        })
    return output


def parse_size(value):
    try:
        size = tuple(map(int, value.lower().split("x")))
    except ValueError as error:
        raise argparse.ArgumentTypeError("use WIDTHxHEIGHT") from error
    if size not in CANVASES:
        raise argparse.ArgumentTypeError("choose one of the three defined receiver canvases")
    return size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--runner", required=True, type=Path, help="ArtCnnCheck.exe with its sibling runtime")
    parser.add_argument("--host", required=True, type=Path, help="existing native D3D11 EffectLab.exe")
    parser.add_argument("--pyav", required=True, type=Path)
    parser.add_argument("--adapter", help="Vulkan's exact receiver adapter name")
    parser.add_argument("--zh-font", type=Path)
    parser.add_argument("--ja-font", type=Path)
    parser.add_argument("--crf", type=int, choices=range(18, 44), default=34)
    parser.add_argument("--frames", type=int, choices=range(4, 25), default=6)
    parser.add_argument("--match-payload", action="store_true")
    parser.add_argument("--font", choices=("smooth", "bitmap", "both"), default="both")
    parser.add_argument("--canvases", nargs="+", type=parse_size, default=CANVASES)
    args = parser.parse_args()
    if args.work.resolve().parent.parent != REPO / "work":
        parser.error("choose a fresh report directory under E:/VN-Upscaler/work/<study>")
    args.runner = args.runner.resolve(strict=True)
    args.host = args.host.resolve(strict=True)
    args.shader = SHADER.resolve(strict=True)
    dll = args.runner.with_name("libplacebo-387.dll")
    if sha256(args.shader) != ARTCNN_SHA256 or sha256(dll) != PLACEBO_SHA256:
        raise ValueError("unexpected original ArtCNN or libplacebo build")
    args.work = args.work.resolve()
    args.work.mkdir(parents=True)
    codec = Codec(args.pyav.resolve(strict=True))
    scratch = args.work / "host-effect"
    effects = REPO / "src/Effects"
    effect = stage_effect(scratch, effects / "CuNNy2/CuNNy-4x16-NVL.hlsl", effects)
    result = {"artcnn_shader_sha256": ARTCNN_SHA256, "placebo_sha256": PLACEBO_SHA256,
              "host_runner_sha256": sha256(args.host), "receiver_runner_sha256": sha256(args.runner), "host_shader": effect,
              "codec_runtime": codec.av.__version__, "encoder": "8-bit BT.709 limited libx264, 15 Hz stationary frames",
              "match_payload": args.match_payload, "frames_per_clip": args.frames,
              "sources": [], "media": [], "renderer": [], "results": []}
    sheets = []
    font_modes = ("smooth", "bitmap") if args.font == "both" else (args.font,)
    for index, original in enumerate(ORIGINALS):
        for native in SOURCE_DIMENSIONS:
            for font in font_modes:
                case = f"{original.stem}-{canvas_size(native)}-{font}"
                print(case, flush=True)
                root = args.work / case
                reference, mask, top, streams, placement, info = prepare(args, index, original, native,
                                                                          font == "bitmap", scratch, root)
                result["sources"].append({"scene": case, **info})
                media, runs, rows, sheet = run_scene(args, codec, case, reference, mask, top, streams, placement, root)
                result["media"].extend(media)
                result["renderer"].extend(runs)
                result["results"].extend(rows)
                sheets.extend(sheet)
                result["summary"] = summarize(result["results"])
                (args.work / "mobile-routes.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if sheets:
        labels = {"reference": "Authored reference", "receiver-lanczos": "Receiver Lanczos",
                  "receiver-artcnn": "Receiver ArtCNN", "host-full": "Host CuNNy", "dual": "Host + receiver"}
        save_contact_sheet(args.work / "mobile-dialogue.png", "Mobile canvas | actual H.264 and upscalers", sheets, labels)


if __name__ == "__main__":
    main()
