"""Measure different H.264 bit allocations for a user-selected dialogue rectangle."""

import argparse
import json
from pathlib import Path
from statistics import mean
import struct

import numpy as np
from PIL import Image, ImageFilter

from dialogue_sequence import COUNT, FPS, NATIVE, OUTPUT, authored_frames, decoded_frames, luma, run_receiver, score_sequence
from mobile_paths import Codec, ORIGINALS, REPO, SHADER
from nvenc_dialogue import make_source
from run_matrix import ARTCNN_SHA256, PLACEBO_SHA256, sha256
from fixtures import font_pair


PADDED = (848, 480)
PADDING_LEFT = (PADDED[0] - NATIVE[0]) // 2


def authors_roi(sequence):
    size = sequence[0][2].size
    bounds = [mask.getbbox() for _, _, mask, _ in sequence if mask.getbbox()]
    if not bounds:
        raise ValueError("at least one authored frame must have dialogue")
    # One fixed rectangle approximates a user-drawn selection in source coordinates.
    pixels = [reducer(round(box[index] * NATIVE[index % 2] / size[index % 2]) for box in bounds)
              for index, reducer in enumerate((min, min, max, max))]
    left, top, right, bottom = pixels
    if not (0 <= left < right <= NATIVE[0] and 0 < top < bottom <= NATIVE[1] and bottom - top < top):
        raise ValueError("could not fit a matching control rectangle above the dialogue")
    return left, top, right, bottom


def to_macroblocks(box, content_left=0):
    left, top, right, bottom = box
    return ((left + content_left) // 16 * 16, top // 16 * 16,
            (right + content_left + 15) // 16 * 16, (bottom + 15) // 16 * 16)


def add_canvas_bars(image):
    canvas = Image.new("RGB", PADDED)
    canvas.paste(image, (PADDING_LEFT, 0))
    return canvas


def decode_padded(codec, encoded, target):
    result = []
    with codec.av.open(str(encoded)) as clip, target.open("xb") as output:
        output.write(struct.pack("<II", *NATIVE))
        for frame in clip.decode(video=0):
            if (frame.width, frame.height, frame.format.name) != (*PADDED, "yuv420p") or (
                    frame.colorspace, frame.color_range, frame.color_primaries, frame.color_trc) != (1, 1, 1, 1):
                raise ValueError("the padded encoding changed its recorded geometry or color type")
            if frame.pts is None:
                raise ValueError("decoded frame lacks a presentation timestamp")
            # The active interval starts at an even chroma boundary. Keep interleaved UV intact.
            active = frame.to_ndarray(format="nv12")[:, PADDING_LEFT:PADDING_LEFT + NATIVE[0]]
            output.write(active.tobytes())
            result.append(active[:NATIVE[1]].copy())
    if len(result) != COUNT:
        raise ValueError("the padded encoding did not decode every frame")
    return result


def region_filter(av, template, box, offset):
    left, top, right, bottom = box
    graph = av.filter.Graph()
    region = graph.add("addroi", x=str(left), y=str(top), w=str(right - left), h=str(bottom - top), qoffset=offset)
    graph.link_nodes(graph.add_buffer(template=template), region, graph.add("buffersink"))
    graph.configure()
    return graph


def same_text_preparation(top, radius, keep_edges):
    def prepare(image):
        rgb = np.asarray(image, dtype=np.float32)
        smooth = np.asarray(image.filter(ImageFilter.GaussianBlur(radius)), dtype=np.float32)
        delta = smooth - rgb
        height = image.height
        weight = np.clip((top - np.arange(height, dtype=np.float32)) / 12, 0, 1)[:, None, None]
        if keep_edges:
            # Retain high-contrast artwork edges. Only remove small local variations.
            strength = np.max(np.abs(delta), axis=2, keepdims=True)
            weight = weight * np.clip((11 - strength) / 8, 0, 1)
        altered = np.rint(rgb + weight * delta).astype(np.uint8)
        if not np.array_equal(altered[top:], rgb[top:]):
            raise ValueError("a source preparation changed protected dialogue pixels")
        return Image.fromarray(altered)
    return prepare


def encode(codec, source, file, rate, box=None, offset=None):
    bitrate = rate * 1000
    graph = region_filter(codec.av, source[0], box, offset) if box else None
    packets = []
    with codec.av.open(str(file), "w") as output:
        stream = output.add_stream("libx264", rate=FPS)
        stream.width, stream.height = source[0].width, source[0].height
        stream.pix_fmt = "yuv420p"
        context = stream.codec_context
        context.bit_rate = bitrate
        context.gop_size, context.max_b_frames = 24, 0
        context.colorspace = context.color_primaries = context.color_range = context.color_trc = 1
        stream.options = {"preset": "fast", "tune": "zerolatency", "aq-mode": "1", "maxrate": str(bitrate),
                          "bufsize": str(max(bitrate // 2, 60_000)), "threads": "1", "sc_threshold": "0"}

        def mux(encoded):
            for packet in encoded:
                packets.append((packet.pts, packet.size))
                output.mux(packet)

        for original in source:
            frame = original
            if graph:
                graph.push(original)
                frame = graph.pull()
                if frame.pts != original.pts or not any(kind.name == "REGIONS_OF_INTEREST" for kind in frame.side_data):
                    raise ValueError("the selected position did not reach the H.264 encoder input")
                if not np.array_equal(original.to_ndarray(), frame.to_ndarray()):
                    raise ValueError("ROI metadata changed the original image before encoding")
            mux(stream.encode(frame))
        mux(stream.encode())
    if [pts for pts, _ in packets] != list(range(COUNT)):
        raise ValueError("unexpected H.264 frame/packet sequence")
    sizes = [size for _, size in packets]
    payload = sum(sizes)
    return {"file": file.name, "sha256": sha256(file), "request_kbps": rate, "target_region": box, "qoffset": offset,
            "payload_bytes": payload, "payload_kbps": payload * 8 * FPS / COUNT / 1000,
            "peak_1s_payload_kbps": max(sum(sizes[start:start + FPS]) for start in range(COUNT - FPS + 1)) * 8 / 1000,
            "packet_sizes": sizes}


def at_equal_payload(codec, source, target, folder, nominal, box, offset):
    seen = {}
    rate = nominal
    for _ in range(7):
        seen[rate] = encode(codec, source, folder / f"h264-{rate}kbps.mp4", rate, box, offset)
        actual = seen[rate]["payload_bytes"]
        if abs(actual / target - 1) <= 0.02:
            break
        low = max((n + 1 for n in seen if seen[n]["payload_bytes"] < target), default=32)
        high = min((n - 1 for n in seen if seen[n]["payload_bytes"] > target), default=4 * nominal)
        remaining = set(range(low, high + 1)) - seen.keys()
        if not remaining:
            break
        rate = min(remaining, key=lambda value: (abs(value - rate * target / actual), value))
    return min(seen.values(), key=lambda item: abs(item["payload_bytes"] - target)), list(seen.values())


def score(sequence, original, plain, art):
    series, _ = score_sequence(sequence, original, plain, art, compare_history=False)
    surround = []
    for _, reference, _, top in sequence:
        surround.append((luma(reference.resize(OUTPUT, Image.Resampling.LANCZOS)).astype(np.int16), top * OUTPUT[1] // reference.height - 24))
    return {
        method: {"glyph_mae": mean(row["glyph_mae"] for row in series if row["method"] == method),
                 "new_glyph_mae": mean(row["fresh_glyph_error"] for row in series
                                       if row["method"] == method and row["fresh_glyph_error"] is not None),
                 "backdrop_mae": mean(float(np.mean(np.abs(output[index, :end].astype(np.int16) - ref[:end])))
                                      for index, (ref, end) in enumerate(surround))}
        for method, output in (("lanczos", plain), ("artcnn", art))
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--pyav", type=Path, required=True)
    parser.add_argument("--adapter")
    parser.add_argument("--rates", type=int, nargs="+", default=(180, 360))
    routing = parser.add_mutually_exclusive_group()
    routing.add_argument("--background-prepass", action="store_true",
                         help="compare source preparation that leaves each dialogue frame untouched")
    routing.add_argument("--padded-canvas", action="store_true", help="place the game inside black encoded borders")
    args = parser.parse_args()
    args.work = args.work.resolve()
    if args.work.parent.parent != REPO / "work" or len(set(args.rates)) != len(args.rates) or not all(80 <= rate <= 1600 for rate in args.rates):
        parser.error("choose a fresh project study path and distinct 80–1600 kbps baseline rates")
    args.runner = args.runner.resolve(strict=True)
    if sha256(args.runner.with_name("libplacebo-387.dll")) != PLACEBO_SHA256 or sha256(SHADER) != ARTCNN_SHA256:
        raise ValueError("the Vulkan renderer and original ArtCNN must match the published study")
    codec = Codec(args.pyav.resolve(strict=True))
    if "addroi" not in codec.av.filter.filters_available or "libx264" not in codec.av.codecs_available:
        raise ValueError("the tested PyAV requires FFmpeg addroi and libx264")
    args.work.mkdir(parents=True)
    fonts = font_pair(None, None)
    style = "source background preparation, no encoder ROI" if args.background_prepass else "fixed H.264 ROI"
    cropped_size = PADDED if args.padded_canvas else NATIVE
    content_left = PADDING_LEFT if args.padded_canvas else 0
    decode = decode_padded if args.padded_canvas else decoded_frames
    report = {"style": style, "encoder": "software libx264", "renderer": "actual Windows Vulkan",
              "native": NATIVE, "rendered": OUTPUT, "frames": COUNT, "fps": FPS, "runner_sha256": sha256(args.runner),
              "encoded": cropped_size, "encoded_content_left": content_left,
              "artwork": [(image.name, sha256(image)) for image in ORIGINALS], "fonts": [(font.name, sha256(font)) for font in fonts],
              "pyav": codec.av.__version__, "cases": []}
    for font in ("smooth", "bitmap"):
        sequence = list(authored_frames(fonts, font == "bitmap"))
        source = make_source(codec, sequence, prepare_native=add_canvas_bars if args.padded_canvas else None)
        dialogue = authors_roi(sequence)
        routes = {"uniform": (source, None, None)}
        if args.background_prepass:
            # Keep the entire dialogue panel from the earliest possible top, including name text.
            top = min(row[3] for row in sequence) * NATIVE[1] // sequence[0][1].height
            for name, radius, preserve in (("background-mild", 0.55, False), ("background-edge-guard", 0.90, True),
                                           ("background-strong", 0.90, False)):
                prepared = make_source(codec, sequence, prepare_native=same_text_preparation(top, radius, preserve))
                if any(not np.array_equal(a.to_ndarray()[top:NATIVE[1]], b.to_ndarray()[top:NATIVE[1]])
                       for a, b in zip(source, prepared, strict=True)):
                    raise ValueError("source preparation changed the Y plane of the protected dialogue panel")
                routes[name] = prepared, None, None
        else:
            correct = to_macroblocks(dialogue, content_left)
            routes.update({"dialogue-mild": (source, correct, "-1/10"), "dialogue-strong": (source, correct, "-1/5")})
            if args.padded_canvas:
                routes["untranslated-control"] = (source, to_macroblocks(dialogue), "-1/5")
            else:
                left, top, right, bottom = correct
                routes["background-control"] = (source, (left, 0, right, bottom - top), "-1/5")
        for nominal in args.rates:
            case = {"font": font, "request_kbps": nominal, "variants": {}}
            target = None
            for name, (stream_source, box, offset) in routes.items():
                print(font, nominal, name, flush=True)
                folder = args.work / f"{font}-{nominal}kbps" / name
                folder.mkdir(parents=True)
                if target is None:
                    selected = encode(codec, stream_source, folder / "h264-baseline.mp4", nominal)
                    target, attempts = selected["payload_bytes"], [selected]
                else:
                    selected, attempts = at_equal_payload(codec, stream_source, target, folder, nominal, box, offset)
                path = folder / "decoded.nv12"
                original = decode(codec, folder / selected["file"], path)
                plain, art, renderer = run_receiver(args, path, folder / "renderer", OUTPUT)
                ratio = selected["payload_bytes"] / target
                case["variants"][name] = {"selected": selected, "ratio": ratio, "within_3_percent": abs(ratio - 1) <= 0.03,
                                           "tries": attempts, "decode_sha256": sha256(path), "renderer": renderer,
                                           "scores": score(sequence, original, plain, art)}
            variants = case["variants"]
            if len({row["decode_sha256"] for row in variants.values()}) != len(variants):
                raise ValueError("the test did not produce distinctly encoded versions")
            report["cases"].append(case)
            output_name = ("background-prepass.json" if args.background_prepass else
                           "padded-canvas.json" if args.padded_canvas else "roi-dialogue.json")
            (args.work / output_name).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
