"""Compare libobs dialogue-region encoding from original, repeatable GPU frames."""

import argparse
from collections import defaultdict
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile

from verify_native_scaler import manifest_metadata, windows
from verify_shared_source import OBS_SHA256, SOURCE_ID, open_module, require
from obs_record import ENCODERS, Obs, P, S, U, encode_local


WIDTH, HEIGHT = 1280, 960
REGION = (48, 676, 1232, 940)
MARKER = (24, 20, 132, 92)
FRAME_LEVELS = (35, 71, 107, 143, 179, 215)
SCRIPT_LINES = (
    ("列車の窓に、雨粒がひとつずつ色を残した。", "确认灯塔亮起的顺序，然后回来。"),
    ("夜色挡住了站牌，只剩钟面的两个数字。", "駅前の地図には、古い桟橋が描いてある。"),
    ("曇りガラスの向こうで紙片が揺れている。", "潮水退到更远的地方，沙滩上没有脚印。"),
    ("如果离开这间阅览室，记得把灯留给下一位。", "The tide was quiet, but the distant bridge was not."),
    ("弁当箱を開けると、小さな手紙が一枚あった。", "手写地址只缺最后一个字。下一站就能看清。"),
    ("屋根の下にいた人が、雨が止むまで待とうと言った。", "角落的对白会继续显示，直到翻开下一页。"),
)
PALETTE = ((231, 234, 237), (226, 188, 104), (111, 188, 208), (169, 174, 187), (220, 162, 180), (234, 237, 220))


def digest(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def prepare(args):
    import numpy as np
    from PIL import Image, ImageDraw, ImageFont, ImageOps

    work = args.work.resolve()
    require(work.drive.casefold() == "e:", "Keep all original frames and references on E")
    work.mkdir(parents=True, exist_ok=False)
    photos = [ImageOps.fit(Image.open(path).convert("RGB"), (WIDTH, HEIGHT), Image.Resampling.LANCZOS) for path in args.art]
    fonts = {size: ImageFont.truetype(str(args.font), size) for size in (18, 23, 27)}
    rng = np.random.default_rng(415601)
    frames = []
    with (work / "frames.bgra").open("xb") as packed:
        for index, (level, lines, ink) in enumerate(zip(FRAME_LEVELS, SCRIPT_LINES, PALETTE, strict=True)):
            background = np.asarray(photos[index % len(photos)], dtype=np.int16)
            background = np.roll(background, (index * 13, index * 37), axis=(0, 1))
            # Restrict the high-frequency movement to art so small dialogue has to compete for bits.
            grain = rng.integers(-13, 14, (HEIGHT, WIDTH, 1), dtype=np.int16)
            motion = Image.fromarray(np.clip(background + grain, 0, 255).astype(np.uint8))
            canvas = motion.convert("RGBA")
            panel = Image.new("RGBA", canvas.size)
            panel_draw = ImageDraw.Draw(panel)
            panel_draw.rounded_rectangle((48, 689, 1231, 934), radius=17, fill=(15, 19, 31, 221),
                                         outline=(103, 122, 152, 216), width=2)
            canvas = Image.alpha_composite(canvas, panel).convert("RGB")
            draw = ImageDraw.Draw(canvas)
            draw.rectangle(MARKER, fill=(level,) * 3)
            draw.line((80, 748, 1202, 748), fill=(91, 108, 127), width=1)
            fonts_for_lines = (fonts[23], fonts[27], fonts[23], fonts[18])
            positions = ((83, 713), (83, 768), (83, 820), (1040, 887))
            phrases = ("港口阅览室  /  AFTER THE TIDE", lines[0], lines[1], "继续  ·  BACKLOG")
            ink_mask = Image.new("L", canvas.size)
            mask_draw = ImageDraw.Draw(ink_mask)
            for spot, text, font in zip(positions, phrases, fonts_for_lines, strict=True):
                draw.text(spot, text, fill=ink, font=font)
                mask_draw.text(spot, text, fill=255, font=font)
            rgb = np.asarray(canvas)
            pixels = np.empty((HEIGHT, WIDTH, 4), dtype=np.uint8)
            pixels[:, :, :3] = rgb[:, :, ::-1]
            pixels[:, :, 3] = 255
            packed.write(pixels.tobytes())
            paint_file, mask_file = work / f"scene-{index}.png", work / f"ink-{index}.png"
            canvas.save(paint_file)
            ink_mask.save(mask_file)
            frames.append({"level": level, "image": paint_file.name, "ink": mask_file.name, "picture_sha256": digest(paint_file),
                           "ink_sha256": digest(mask_file)})
    payload = {"size": [WIDTH, HEIGHT], "region": REGION, "marker": MARKER, "frames": frames,
               "packed_sha256": digest(work / "frames.bgra"), "art_sha256": [digest(path) for path in args.art],
               "font_sha256": digest(args.font)}
    (work / "source.json").write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    print(work)


def score(file, data, manifest, codec):
    import av
    import numpy as np
    from PIL import Image

    reader_ids = {"h264": "h264", "hevc": "hevc", "av1": "av1"}
    left, top, right, bottom = manifest["region"]
    outside = np.ones((HEIGHT, WIDTH), dtype=bool)
    outside[top:bottom, left:right] = False
    marker_x0, marker_y0, marker_x1, marker_y1 = manifest["marker"]
    outside[marker_y0 - 32:marker_y1 + 32, :marker_x1 + 64] = False
    refs = []
    weights = np.array((0.2126, 0.7152, 0.0722), dtype=np.float32) * (219 / 255)
    for scene in manifest["frames"]:
        source, mask = data / scene["image"], data / scene["ink"]
        require(digest(source) == scene["picture_sha256"] and digest(mask) == scene["ink_sha256"], "Scene reference changed")
        target = 16 + np.asarray(Image.open(source), dtype=np.float32) @ weights
        alpha = np.asarray(Image.open(mask))
        core = alpha >= 200
        edge = (alpha > 5) & (alpha < 200)
        background = np.asarray(target[outside], dtype=np.float32)
        refs.append((target, core, edge, background, 16 + scene["level"] * 219 / 255))

    by_scene = defaultdict(list)
    unmatched = packet_bytes = 0
    with av.open(str(file)) as container:
        stream = container.streams.video[0]
        require((stream.width, stream.height) == (WIDTH, HEIGHT), "Encoder did not keep the original study geometry")
        decoder = stream.codec_context.codec
        require(decoder.canonical_name == reader_ids[codec], "The decoder selected the wrong codec")
        for packet in container.demux(stream):
            packet_bytes += packet.size
            for frame in packet.decode():
                require(frame.format.name in ("yuv420p", "nv12"), f"Unexpected 8-bit luma plane {frame.format.name}")
                plane = frame.planes[0]
                luma = np.frombuffer(plane, dtype=np.uint8).reshape(HEIGHT, plane.line_size)[:, :WIDTH].astype(np.float32)
                marker = float(luma[42:68, 62:96].mean())
                index = min(range(len(refs)), key=lambda i: abs(marker - refs[i][4]))
                target, core, edge, background, expected_marker = refs[index]
                if abs(expected_marker - marker) > 7:
                    unmatched += 1
                    continue
                residual = abs(luma - target)
                by_scene[index].append((float(residual[core].mean()), float(residual[edge].mean()),
                                        float(abs(luma[outside] - background).mean())))
    counts = [len(by_scene[index]) for index in range(len(refs))]
    matched = sum(counts)
    require(matched >= 35 and min(counts) >= 2 and unmatched <= 3, "Too few scene-identified decoded frames")
    per_scene = [tuple(statistics.mean(metric) for metric in zip(*by_scene[index])) for index in range(len(refs))]
    glyph_core, glyph_edge, art = [statistics.mean(values) for values in zip(*per_scene)]
    return {"decoder": decoder.name, "matched_frames": matched, "unmatched_frames": unmatched, "scene_counts": counts,
            "video_kbit_per_s": packet_bytes * 8 * 15 / ((matched + unmatched) * 1000),
            "glyph_core_luma_mae": glyph_core, "glyph_edge_luma_mae": glyph_edge, "art_luma_mae": art,
            "per_scene_core_edge_art_mae": per_scene, "file_sha256": digest(file)}


def record(args, root, result):
    reader = windows.artifact(args.reader, "SharedTextureCheck.exe")
    module = windows.artifact(args.module, "vn-shared-texture-lab.dll")
    runtime = args.obs_runtime.resolve(strict=True)
    source_data = args.data.resolve(strict=True)
    require(runtime.drive.casefold() == source_data.drive.casefold() == "e:", "Keep the portable runtime and references on E")
    require(digest(runtime / "bin/64bit/obs.dll") == OBS_SHA256, "Unexpected portable OBS bytes")
    settings = json.loads((source_data / "source.json").read_text(encoding="utf-8"))
    pack = source_data / "frames.bgra"
    require(settings["size"] == [WIDTH, HEIGHT] and settings["region"] == list(REGION) and settings["marker"] == list(MARKER),
            "Unexpected test corpus geometry")
    require(digest(pack) == settings["packed_sha256"], "Original packed corpus changed")
    result["source_sha256"] = settings["packed_sha256"]
    result["reader_sha256"], result["source_module_sha256"] = digest(reader), digest(module)
    adapter_list = json.loads(subprocess.run([str(reader), "--adapters"], capture_output=True, check=True, timeout=6).stdout)
    devices = [device for device in adapter_list["adapters"] if device["vendor"] == 0x10DE and not device["software"]]
    require(len(devices) == 1, "The study needs one NVIDIA render/OBS target to hold hardware constant")
    device = result["adapter"] = devices[0]
    token = root / "roi.vns"
    clip = root / "dialogue.mp4"
    pattern = ("--fixture-sequence", str(token), str(pack), str(WIDTH), str(HEIGHT), "300", str(device["low_luid"]),
               str(device["high_luid"]), "9000")
    with (root / "producer.stdout").open("wb") as stdout, (root / "producer.stderr").open("wb") as stderr:
        producer = subprocess.Popen([str(reader), *pattern], cwd=root, stdout=stdout, stderr=stderr,
                                    creationflags=windows.CREATE_NO_WINDOW)
    obs = None
    try:
        texture = windows.wait_for(lambda: manifest_metadata(token), "owned exact study texture", 8)
        require(texture["producer_pid"] == producer.pid and texture["luid"] == (device["low_luid"], device["high_luid"]),
                "The texture belongs to a different producer or graphics device")
        obs = Obs(runtime)
        config = root / "obs-config"
        config.mkdir()
        require(obs.start(config, WIDTH, HEIGHT, device["index"]) == (WIDTH, HEIGHT), "The study output must have original geometry")
        open_module(obs, module, root)
        with ExitStack() as stack:
            data = obs.data(stack, {"manifest_path": token})
            source = obs.call("obs_source_create", P, (S, S, P, P), SOURCE_ID, b"controlled dialogue scene", data, None)
            require(source, "Could not create the fixture's OBS source")
            stack.callback(obs.call, "obs_source_release", None, (P,), source)
            obs.call("obs_set_output_source", None, (U, P), 0, source)
            stack.callback(obs.call, "obs_set_output_source", None, (U, P), 0, None)
            windows.wait_for(lambda: obs.call("obs_source_get_width", U, (P,), source) == WIDTH, "matched source dimensions", 5)
            override = {"bitrate": args.bitrate}
            if args.encoder == "x264":
                override.update({"preset": "veryfast", "x264opts": "aq-mode=1"})
            region = (*REGION, args.priority) if args.priority else None
            encode_local(obs, stack, clip, result, args.encoder, frame_target=49, overrides=override, region=region)
    finally:
        if obs:
            obs.release()
        code = producer.wait(timeout=11) if producer.poll() is None else producer.returncode
    require(code == 0 and not token.exists(), "The scoped sequence producer did not finish or remove its manifest")
    result["measurements"] = score(clip, source_data, settings, ENCODERS[args.encoder][2])


def run(args):
    root = Path(tempfile.mkdtemp(prefix=f"roi-encode-{args.encoder}-", dir=windows.PROJECT_ROOT / "work"))
    print(root, flush=True)
    result = {"status": "failed", "encoder": args.encoder, "priority": args.priority, "nominal_kbit_per_s": args.bitrate}
    try:
        record(args, root, result)
        result["status"] = "pass"
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
    finally:
        (root / "result.json").write_text(json.dumps(result, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        print(json.dumps({"status": result["status"], "error": result.get("error")}))
    return int(result["status"] != "pass")


def summarize(args):
    sources = set()
    grouped = defaultdict(list)
    for raw in args.result:
        path = raw.resolve(strict=True)
        require(path.drive.casefold() == "e:", "Use E-drive evidence")
        data = json.loads(path.read_text(encoding="utf-8"))
        require(data["status"] == "pass", f"Cannot aggregate a failed run: {path}")
        sources.add(data["source_sha256"])
        key = (data["encoder"], data["nominal_kbit_per_s"], data["priority"])
        grouped[key].append((path, data["measurements"]))
    require(len(sources) == 1, "All comparisons must use the same original sequence")
    fields = ("glyph_core_luma_mae", "glyph_edge_luma_mae", "art_luma_mae", "video_kbit_per_s")
    medians = {
        key: {field: statistics.median(row[field] for _, row in runs) for field in fields}
        for key, runs in grouped.items()
    }
    report = []
    for (encoder, requested, priority), runs in sorted(grouped.items()):
        baseline = medians.get((encoder, requested, 0))
        require(baseline, f"Missing zero-priority control for {encoder} at {requested} kbit/s")
        sample = medians[(encoder, requested, priority)]
        report.append({"encoder": encoder, "nominal_kbit_per_s": requested, "priority": priority,
                       "measurements": sample, "relative_to_unbiased_percent": {
                           field: (sample[field] / baseline[field] - 1) * 100 for field in fields
                       }, "independent_runs": [{"file": str(path), "sha256": digest(path),
                                                  "frames": row["matched_frames"], "metrics": {field: row[field] for field in fields}}
                                                 for path, row in runs]})
    output = args.out.resolve()
    require(output.drive.casefold() == "e:", "Keep the aggregate report on E")
    payload = {"input_sha256": sources.pop(), "meaning": "Lower luma error is better; encoded video bitrate excludes audio and the MP4 container.",
               "groups": report}
    with output.open("x", encoding="utf-8") as stream:
        json.dump(payload, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    prep = sub.add_parser("prepare")
    prep.add_argument("--work", type=Path, required=True)
    prep.add_argument("--font", type=Path, required=True)
    prep.add_argument("--art", nargs=2, type=Path, required=True)
    emit = sub.add_parser("record")
    for flag in ("reader", "module", "obs-runtime", "data"):
        emit.add_argument(f"--{flag}", type=Path, required=True)
    emit.add_argument("--encoder", choices=tuple(key for key in ENCODERS if not key.endswith("texture")), required=True)
    emit.add_argument("--bitrate", type=int, default=550)
    emit.add_argument("--priority", type=float, default=0)
    aggregate = sub.add_parser("summarize")
    aggregate.add_argument("--out", type=Path, required=True)
    aggregate.add_argument("--result", action="append", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "prepare":
        prepare(args)
        return 0
    if args.command == "summarize":
        summarize(args)
        return 0
    if not -0.5 <= args.priority <= 0.5 or not 300 <= args.bitrate <= 6000:
        parser.error("Choose a priority between -0.5 and 0.5 and a bitrate between 300 and 6000 kbit/s")
    return run(args)


if __name__ == "__main__":
    raise SystemExit(main())
