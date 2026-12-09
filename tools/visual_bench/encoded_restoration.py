"""Compare existing D3D11 effects on controlled H.264 visual-novel input."""

import argparse
from collections import defaultdict
from fractions import Fraction
import json
from pathlib import Path
import shutil
import subprocess

import av
from av.video.reformatter import ColorRange, Colorspace, VideoReformatter
from PIL import Image

from benchmark import comparison_sheet, luma, read_image, score_region, write_json
from effect_bench import digest


FRAME_RATE = 30
DWELL_FRAMES = 4
AT_SOURCE = ("bilinear", "cunny", "restore", "restore-soft")
AT_DOUBLE = ("lanczos", "anime4k-small", "cunny", "restore-cunny", "restore-soft-cunny")
RESTORATION_ASSETS = ("Anime4K_Restore_S.hlsl", "Anime4K_Restore_Soft_S.hlsl")


def encode_group(dataset, clip, scenes, crf, reformatter):
    with av.open(str(clip), "w") as output:
        stream = output.add_stream("libx264", rate=FRAME_RATE)
        stream.width, stream.height = scenes[0]["width"], scenes[0]["height"]
        stream.pix_fmt = "yuv420p"
        stream.codec_context.thread_count = 1
        stream.codec_context.colorspace = 1
        stream.codec_context.color_range = 1
        stream.codec_context.color_primaries = 1
        stream.codec_context.color_trc = 1
        stream.options = {"preset": "veryfast", "tune": "zerolatency", "crf": str(crf),
                          "x264-params": "colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=off"}
        for index, scene in enumerate(scenes):
            with Image.open(dataset / "source" / f"{scene['name']}.png") as image:
                rgb = av.VideoFrame.from_image(image.convert("RGB"))
            yuv = reformatter.reformat(rgb, format="yuv420p", dst_colorspace=Colorspace.ITU709,
                                       src_color_range=ColorRange.JPEG, dst_color_range=ColorRange.MPEG,
                                       dst_color_primaries=1, dst_color_trc=1, threads=1)
            for repeat in range(DWELL_FRAMES):
                yuv.pts = index * DWELL_FRAMES + repeat
                yuv.time_base = Fraction(1, FRAME_RATE)
                for packet in stream.encode(yuv):
                    output.mux(packet)
        for packet in stream.encode():
            output.mux(packet)


def decode_group(clip, directory, scenes, reformatter):
    expected = {index * DWELL_FRAMES + DWELL_FRAMES // 2: scene for index, scene in enumerate(scenes)}
    report = {}
    with av.open(str(clip)) as source:
        for index, frame in enumerate(source.decode(video=0)):
            scene = expected.get(index)
            if scene is None:
                continue
            if frame.colorspace != 1 or frame.color_range != 1:
                raise ValueError(f"{clip.name} did not decode as BT.709 limited range")
            rgb = reformatter.reformat(frame, format="rgb24", src_colorspace=Colorspace.ITU709,
                                       src_color_range=ColorRange.MPEG, dst_color_range=ColorRange.JPEG,
                                       threads=1)
            target = directory / f"{scene['name']}.png"
            rgb.to_image().save(target)
            report[scene["name"]] = {"sha256": digest(target), "frame_index": index, "pts": frame.pts,
                                     "video_matrix": frame.colorspace, "video_range": frame.color_range}
    if len(report) != len(expected):
        raise ValueError(f"{clip.name} did not contain all expected source frames")
    return report


def run_effect(runner, compiler, source, outfile, width, height, preset):
    arguments = [str(runner), str(compiler), preset, str(source), str(outfile), str(width), str(height), "0", "native"]
    for attempt in range(2):
        try:
            result = subprocess.run(arguments, capture_output=True, encoding="utf-8", errors="replace",
                                    timeout=40, check=False)
            break
        except subprocess.TimeoutExpired:
            if attempt or outfile.exists():
                raise
    if result.returncode or not outfile.is_file():
        raise RuntimeError(f"{source.name}/{preset}: {result.returncode} {result.stderr}")
    return dict(json.loads(result.stdout), launch_attempts=attempt + 1)


def analyze(dataset, output, runner, compiler, scenes, use_sheets):
    records = []
    for scene in scenes:
        name = scene["name"]
        decoded = output / "decoded" / f"{name}.png"
        for scale, presets in ((1, AT_SOURCE), (2, AT_DOUBLE)):
            size = (scene["width"] * scale, scene["height"] * scale)
            truth = read_image(dataset / ("source" if scale == 1 else "reference") / decoded.name, size)
            luma_ref = luma(truth)
            views = {}
            for preset in presets:
                variant = output / f"{scale}x" / preset
                variant.mkdir(exist_ok=True, parents=True)
                target = variant / decoded.name
                execution = run_effect(runner, compiler, decoded, target, *size, preset)
                image = read_image(target, size)
                views[preset] = image
                measure = luma(image)
                regions = {"whole": (0, 0, 1, 1), "text": scene["text_probe"], "artwork": scene["artwork_probe"]}
                records.append({"scene": name, "scale": scale, "preset": preset, "sha256": digest(target),
                                "gpu": execution, "scores": {
                                    label: score_region(measure, luma_ref, rect) for label, rect in regions.items()
                                }})
            if use_sheets and name in {"adv43_complete", "nvl_page"}:
                comparison_sheet(views, truth, scene["text_probe"], output / f"{name}-{scale}x-comparison.png")
    return records


def run(options):
    output = options.out.resolve()
    output.mkdir(parents=True)
    runner = Path(shutil.copy2(options.runner.resolve(strict=True), output / "EffectLab.exe"))
    dataset = options.dataset.resolve(strict=True)
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    scenes = manifest["scenes"]
    groups = defaultdict(list)
    for scene in scenes:
        for item in (scene["name"], scene["sequence"]):
            if Path(item).name != item or not item.isascii() or not item.replace("_", "").isalnum():
                raise ValueError(f"Unexpected fixture name {item!r}")
        if scene["width"] % 2 or scene["height"] % 2:
            raise ValueError("The H.264 4:2:0 fixture requires even source sizes")
        groups[(scene["sequence"], scene["width"], scene["height"])].append(scene)

    compiler = output / "compiler"
    assets = compiler / "effects"
    shutil.copytree(options.effects.resolve(strict=True), assets)
    for name in RESTORATION_ASSETS:
        shutil.copyfile(options.anime4k_dir / name, assets / "Anime4K" / name)
    (compiler / ".vn-effect-lab").touch(exist_ok=False)
    report = {"dataset": str(dataset), "dataset_sha256": digest(dataset / "manifest.json"), "pyav": av.__version__,
              "runner_sha256": digest(runner), "video_color": "H.264 8-bit YUV420 BT.709 limited-range",
              "shaders": {path.relative_to(assets).as_posix(): digest(path)
                          for path in sorted(assets.rglob("*")) if path.suffix in (".hlsl", ".hlsli")},
              "fps": FRAME_RATE, "dwell_frames": DWELL_FRAMES, "qualities": {}}
    for crf in options.crf:
        folder = output / f"crf-{crf}"
        decoded = folder / "decoded"
        decoded.mkdir(parents=True)
        samples = []
        reformatter = VideoReformatter()
        for (name, width, height), group in groups.items():
            clip = folder / f"{name}-{width}x{height}.mp4"
            encode_group(dataset, clip, group, crf, reformatter)
            samples.append({"clip": str(clip), "sha256": digest(clip), "bytes": clip.stat().st_size,
                            "frames": decode_group(clip, decoded, group, reformatter)})
        details = {"videos": samples, "measures": analyze(dataset, folder, runner, compiler, scenes, options.sheets)}
        report["qualities"][crf] = details
        write_json(output / "encoded-restoration.json", report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--effects", type=Path, required=True)
    parser.add_argument("--anime4k-dir", type=Path, default=Path(__file__).resolve().parents[2] / "src/Effects/Anime4K")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--crf", type=int, choices=range(0, 52), metavar="0–51", nargs="+", default=[23, 34])
    parser.add_argument("--sheets", action="store_true")
    run(parser.parse_args())


if __name__ == "__main__":
    main()
