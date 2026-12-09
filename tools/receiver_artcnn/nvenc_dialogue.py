"""Compare H.264, HEVC and AV1 NVENC on the same visual-novel frame sequence."""

import argparse
from fractions import Fraction
import json
from pathlib import Path
import statistics

from PIL import Image

from dialogue_sequence import (
    AUTHOR, COUNT, FPS, NATIVE, OUTPUT, authored_frames, decoded_frames, run_receiver, score_sequence, summarize,
)
from mobile_paths import Codec, ORIGINALS, REPO, SHADER
from run_matrix import ARTCNN_SHA256, PLACEBO_SHA256, sha256
from artwork_suite import save_contact_sheet
from fixtures import font_pair


ENCODERS = {"h264": "h264_nvenc", "hevc": "hevc_nvenc", "av1": "av1_nvenc"}


def make_source(codec, authored, sampling="yuv420p", prepare_native=None):
    ranges, spaces = codec.color
    candidate = []
    for index, (_, reference, _, _) in enumerate(authored):
        native = reference.resize(NATIVE, Image.Resampling.BOX)
        rgb = codec.av.VideoFrame.from_image(prepare_native(native) if prepare_native else native)
        frame = codec.converter.reformat(rgb, format=sampling, dst_colorspace=spaces.ITU709,
                                         src_color_range=ranges.JPEG, dst_color_range=ranges.MPEG,
                                         dst_color_primaries=1, dst_color_trc=1, threads=1)
        frame.pts, frame.time_base = index, Fraction(1, FPS)
        candidate.append(frame)
    return candidate


def encode(codec, source, name, kbps, gpu, file, *, sampling="yuv420p"):
    counts, packet_pts = [], []
    bitrate = kbps * 1000
    with codec.av.open(str(file), "w") as output:
        stream = output.add_stream(ENCODERS[name], rate=FPS)
        stream.width, stream.height = NATIVE
        stream.pix_fmt = sampling
        context = stream.codec_context
        context.bit_rate = bitrate
        context.gop_size = 24
        context.max_b_frames = 0
        context.colorspace = context.color_primaries = context.color_range = context.color_trc = 1
        stream.options = {"preset": "p4", "tune": "ll", "rc": "cbr", "gpu": str(gpu), "zerolatency": "1",
                          "rc-lookahead": "0", "spatial_aq": "0", "temporal_aq": "0",
                          "maxrate": str(bitrate), "bufsize": str(max(bitrate // 2, 64_000))}

        def mux(packets):
            for packet in packets:
                counts.append(packet.size)
                packet_pts.append(packet.pts)
                output.mux(packet)

        for frame in source:
            mux(stream.encode(frame))
        mux(stream.encode())
    with codec.av.open(str(file)) as input_stream:
        actual = input_stream.streams.video[0].codec_context
        actual_name, profile = actual.codec.canonical_name, actual.profile
    if actual_name != name or sorted(packet_pts) != list(range(COUNT)) or len(counts) != COUNT:
        raise ValueError(f"{ENCODERS[name]} produced an unexpected frame order or container codec")
    return {"encoder": ENCODERS[name], "signaled_codec": actual_name, "profile": profile, "requested_sampling": sampling,
            "request_kbps": kbps,
            "video": str(file), "payload_bytes": sum(counts), "packets": counts,
            "payload_kbps": sum(counts) * 8 * FPS / COUNT / 1000}


def match_payload(codec, source, name, nominal, gpu, parent, target, *, sampling="yuv420p"):
    tried = {}

    def attempt(rate):
        path = parent / f"request-{rate}-kbps.mp4"
        tried[rate] = encode(codec, source, name, rate, gpu, path, sampling=sampling)
        return tried[rate]["payload_bytes"]

    rate = nominal
    for _ in range(5):
        measured = attempt(rate)
        if abs(measured - target) <= target * 0.03:
            break
        lower = max((n for n in tried if tried[n]["payload_bytes"] < target), default=64)
        upper = min((n for n in tried if tried[n]["payload_bytes"] > target), default=nominal * 4)
        if lower > upper:
            break
        rebalance = int(round(rate * target / measured))
        candidate = max(lower, min(upper, rebalance))
        if candidate in tried:
            untested = [n for n in range(lower, upper + 1) if n not in tried]
            if not untested:
                break
            candidate = min(untested, key=lambda value: abs(value - (lower + upper) / 2))
        rate = candidate
    return min(tried.values(), key=lambda item: abs(item["payload_bytes"] - target)), list(tried.values())


def luma_result(rows):
    held = [row for row in rows if row["phase"] in ("first-hold", "second-hold")]
    results = {}
    for name, data, field in (("glyph_mae", rows, "glyph_mae"), ("fresh_glyph_error", rows, "fresh_glyph_error"),
                              ("held_flicker", held, "stable_flicker")):
        samples = [row[field] for row in data if row[field] is not None]
        results[name] = statistics.mean(samples) if samples else None
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--pyav", type=Path, required=True)
    parser.add_argument("--adapter", help="exact Vulkan GPU name separate from the NVENC device selection")
    parser.add_argument("--gpu", type=int, default=0, help="one NVENC-capable adapter ordinal")
    parser.add_argument("--rates", nargs="+", type=int, default=(180, 360, 700))
    parser.add_argument("--font", choices=("smooth", "bitmap", "both"), default="both")
    args = parser.parse_args()
    args.work = args.work.resolve()
    if args.work.parent.parent != REPO / "work" or not all(80 <= rate <= 1800 for rate in args.rates):
        parser.error("use a fresh E-drive study directory and 80-1800 kbps")
    if args.gpu < 0 or len(set(args.rates)) != len(args.rates):
        parser.error("use one nonnegative GPU index and unique bitrate levels")
    args.runner = args.runner.resolve(strict=True)
    if sha256(args.runner.with_name("libplacebo-387.dll")) != PLACEBO_SHA256 or sha256(SHADER) != ARTCNN_SHA256:
        raise ValueError("the receiver or original ArtCNN build differs from the pinned files")
    codec = Codec(args.pyav.resolve(strict=True))
    fonts = font_pair(None, None)
    args.work.mkdir(parents=True)
    report = {"source": NATIVE, "author_resolution": AUTHOR, "receiver": OUTPUT, "fps": FPS,
              "frames": COUNT, "nvenc_gpu_ordinal": args.gpu, "pyav": codec.av.__version__,
              "author_assets": [(path.name, sha256(path)) for path in ORIGINALS],
              "fonts": [(path.name, sha256(path)) for path in fonts], "renderer_sha256": sha256(args.runner),
              "rate_control": "p4, low latency, CBR, same GOP and 8-bit limited BT.709, measured packet bytes",
              "match_tolerance": 0.03, "cases": []}
    modes = ("smooth", "bitmap") if args.font == "both" else (args.font,)
    for mode in modes:
        authored = list(authored_frames(fonts, mode == "bitmap"))
        source = make_source(codec, authored)
        for rate in args.rates:
            experiment = args.work / f"{mode}-{rate}kbps"
            experiment.mkdir()
            records = {"font": mode, "h264_request_kbps": rate, "encodings": []}
            preview = {}
            budget = None
            for name in ENCODERS:
                print(f"{experiment.name}: {name}", flush=True)
                folder = experiment / name
                folder.mkdir()
                if budget is None:
                    chosen = encode(codec, source, name, rate, args.gpu, folder / f"request-{rate}-kbps.mp4")
                    budget, tried = chosen["payload_bytes"], [chosen]
                else:
                    chosen, tried = match_payload(codec, source, name, rate, args.gpu, folder, budget)
                if chosen["payload_bytes"] <= 0:
                    raise RuntimeError("no encoded video payload was produced")
                video, raw = Path(chosen["video"]), folder / "decoded.nv12"
                decoded = decoded_frames(codec, video, raw)
                plain, art, renderer = run_receiver(args, raw, folder / "rendered", OUTPUT)
                rows, snippets = score_sequence(authored, decoded, plain, art, compare_history=False)
                for label, pane in snippets:
                    image_row = preview.setdefault(label, {"reference": pane["reference"]})
                    image_row[name] = pane["artcnn"]
                scores = {method: luma_result([row for row in rows if row["method"] == method])
                          for method in ("lanczos", "artcnn")}
                ratio = chosen["payload_bytes"] / budget
                records["encodings"].append({"codec": name, "selected": chosen, "trials": tried, "payload_ratio": ratio,
                                             "payload_match": abs(ratio - 1.0) <= report["match_tolerance"],
                                             "video_sha256": sha256(video), "decoded_sha256": sha256(raw),
                                             "renderer": renderer, "scores": scores, "phases": summarize(rows)})
            labels = {"reference": "Authored reference", "h264": "H.264 + ArtCNN", "hevc": "HEVC + ArtCNN", "av1": "AV1 + ArtCNN"}
            save_contact_sheet(experiment / "codec-dialogue.png", "Same NVENC source and measured payload", list(preview.items()), labels)
            report["cases"].append(records)
            (args.work / "codec-dialogue.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
