"""Measure colored CJK edges after equal-payload 4:2:0 and 4:4:4 NVENC streams."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image

from dialogue_sequence import COUNT, FPS, NATIVE, OUTPUT, authored_frames, decoded_frames, local_max, run_receiver
from mobile_paths import Codec, ORIGINALS, REPO, SHADER
from nvenc_dialogue import encode, make_source, match_payload
from run_matrix import ARTCNN_SHA256, PLACEBO_SHA256, sha256
from artwork_suite import save_contact_sheet
from fixtures import font_pair


LUMA = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
MAGENTA = (14, -52, 21)
TEAL = (-83, 5, 18)


def color_dialogue(fonts, bitmap):
    for stage, reference, mask, top in authored_frames(fonts, bitmap):
        pixels = np.asarray(reference, dtype=np.float32)
        weight = np.asarray(mask, dtype=np.float32)[..., None] / 255
        # Use different glyph colors in the two rows while preserving the authored backdrop.
        row_offset = top + 91
        pixels[:row_offset] += weight[:row_offset] * MAGENTA
        pixels[row_offset:] += weight[row_offset:] * TEAL
        yield stage, Image.fromarray(np.clip(np.rint(pixels), 0, 255).astype(np.uint8)), mask, top


def color_metrics(authored, outputs):
    sums = {"luma": 0.0, "chroma": 0.0, "edge_chroma": 0.0, "background_bleed": 0.0}
    counts = {name: 0 for name in sums}
    previews = {}
    for index, (stage, picture, mask, top) in enumerate(authored):
        reference = np.asarray(picture.resize(OUTPUT, Image.Resampling.LANCZOS), dtype=np.float32)
        image = outputs[index]
        alpha = np.asarray(mask.resize(OUTPUT, Image.Resampling.BOX))
        glyph = alpha >= 128
        support = alpha >= 16
        nearby = local_max(support)
        edge = nearby & local_max(~glyph)
        bleed = nearby & ~support
        delta = image.astype(np.float32) - reference
        y = delta @ LUMA
        cb = (delta[..., 2] - y) / (2 * (1 - LUMA[2]))
        cr = (delta[..., 0] - y) / (2 * (1 - LUMA[0]))
        chroma = np.hypot(cb, cr)
        for name, error, region in (("luma", abs(y), glyph), ("chroma", chroma, glyph),
                                    ("edge_chroma", chroma, edge), ("background_bleed", chroma, bleed)):
            count = int(np.count_nonzero(region))
            if count:
                sums[name] += float(np.sum(error[region], dtype=np.float64))
                counts[name] += count
        if index in (10, 16, 44):
            region = slice(top * OUTPUT[1] // picture.height, -24), slice(20, 490)
            previews[f"Frame {index} | {stage}"] = {
                "reference": Image.fromarray(reference[region].astype(np.uint8)), "current": Image.fromarray(image[region].copy()),
            }
    return {name: sums[name] / counts[name] for name in sums}, counts, previews


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--runner", required=True, type=Path)
    parser.add_argument("--pyav", required=True, type=Path)
    parser.add_argument("--adapter")
    parser.add_argument("--gpu", type=int, default=0)
    parser.add_argument("--rates", type=int, nargs="+", default=(180, 700))
    parser.add_argument("--codecs", choices=("h264", "hevc"), nargs="+", default=("h264", "hevc"))
    parser.add_argument("--font", choices=("smooth", "bitmap", "both"), default="both")
    args = parser.parse_args()
    args.work = args.work.resolve()
    if args.work.parent.parent != REPO / "work" or args.gpu < 0 or not all(80 <= rate <= 1800 for rate in args.rates):
        parser.error("choose a fresh project study path, supported GPU ordinal and 80-1800 kbps")
    if len(set(args.rates)) != len(args.rates) or len(set(args.codecs)) != len(args.codecs):
        parser.error("use distinct rates and codecs")
    args.runner = args.runner.resolve(strict=True)
    if sha256(args.runner.with_name("libplacebo-387.dll")) != PLACEBO_SHA256 or sha256(SHADER) != ARTCNN_SHA256:
        raise ValueError("the receiver or original ArtCNN differs from the pinned files")
    codec = Codec(args.pyav.resolve(strict=True))
    args.work.mkdir(parents=True)
    fonts = font_pair(None, None)
    styles = ("smooth", "bitmap") if args.font == "both" else (args.font,)
    report = {"raster": NATIVE, "receiver_raster": OUTPUT, "frames": COUNT, "fps": FPS,
              "gpu_ordinal": args.gpu, "runner_sha256": sha256(args.runner), "artcnn_sha256": ARTCNN_SHA256,
              "libplacebo_sha256": PLACEBO_SHA256, "pyav": codec.av.__version__, "cases": [],
              "artwork": [(image.name, sha256(image)) for image in ORIGINALS],
              "fonts": [(font.name, sha256(font)) for font in fonts],
              "glyph_adjustments_rgb": [MAGENTA, TEAL], "values": "limited BT.709 SDR, actual equal-payload native NVENC"}
    for style in styles:
        authored = list(color_dialogue(fonts, style == "bitmap"))
        base = make_source(codec, authored)
        full = make_source(codec, authored, "yuv444p")
        for requested in args.rates:
            for name in args.codecs:
                experiment = args.work / f"{name}-{style}-{requested}kbps"
                experiment.mkdir()
                data = {"codec": name, "font": style, "base_request_kbps": requested, "encodings": []}
                views = {}
                target = None
                for full_chroma, source in ((False, base), (True, full)):
                    sampling = "yuv444p" if full_chroma else "yuv420p"
                    folder = experiment / sampling
                    folder.mkdir()
                    print(f"{experiment.name} {sampling}", flush=True)
                    if full_chroma:
                        chosen, tried = match_payload(codec, source, name, requested, args.gpu, folder, target, sampling=sampling)
                    else:
                        chosen = encode(codec, source, name, requested, args.gpu, folder / "baseline.mp4", sampling=sampling)
                        target, tried = chosen["payload_bytes"], [chosen]
                    video, packed = Path(chosen["video"]), folder / "decoded.planes"
                    decoded_frames(codec, video, packed, full_chroma=full_chroma)
                    lanczos, art, renderer = run_receiver(args, packed, folder / "renderer", OUTPUT, full_chroma=full_chroma, rgb24=True)
                    data_a, points, plots_a = color_metrics(authored, lanczos)
                    data_b, _, plots_b = color_metrics(authored, art)
                    ratio = chosen["payload_bytes"] / target
                    data["encodings"].append({"sampling": sampling, "match_within_3_percent": abs(ratio - 1) <= 0.03,
                                              "payload_ratio": ratio, "chosen": chosen, "trials": tried,
                                              "samples": points, "lanczos": data_a, "artcnn": data_b,
                                              "video_sha256": sha256(video), "packed_sha256": sha256(packed),
                                              "renderer": renderer})
                    for stage, panel in plots_a.items():
                        view = views.setdefault(stage, {"reference": panel["reference"]})
                        view[f"{sampling}-lanczos"] = panel["current"]
                        view[f"{sampling}-artcnn"] = plots_b[stage]["current"]
                labels = {"reference": "Authored reference", "yuv420p-lanczos": "4:2:0 Lanczos", "yuv420p-artcnn": "4:2:0 ArtCNN",
                          "yuv444p-lanczos": "4:4:4 Lanczos", "yuv444p-artcnn": "4:4:4 ArtCNN"}
                save_contact_sheet(experiment / "color-dialogue.png", "Colored dialogue after true NVENC chroma sampling",
                                   list(views.items()), labels)
                report["cases"].append(data)
                (args.work / "chroma-dialogue.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
