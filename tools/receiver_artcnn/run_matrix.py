"""Run real API-387 Vulkan renders on original clean and H.264 visual novel figures."""

import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "upscale_research"))
from artwork_metrics import measure, reference_probes
from artwork_suite import save_contact_sheet, summarize


ARTCNN_SHA256 = "03d0b3d31cb82c898a94a46663021a3e8f02c5a21d69c5cfdf0208de4bfd453e"
PLACEBO_SHA256 = "f9f2aac44e8a3bb93a5affd93753ec85ac3b262f140aab736d1d3c08f592c954"
LUMA = np.asarray((.2126, .7152, .0722), dtype=np.float32)
METHODS = {"stock": "Stock libplacebo", "lanczos": "Receiver Lanczos", "artcnn": "ArtCNN C4F16"}


def sha256(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def source_plane(plane):
    return np.frombuffer(plane, dtype=np.uint8).reshape(plane.height, plane.line_size)[:, :plane.width]


def write_nv12(frame, path, expected_size):
    if frame.format.name != "yuv420p" or (frame.width, frame.height) != expected_size or frame.width % 2 or frame.height % 2:
        raise ValueError("Input must be an even 8-bit YUV 4:2:0 frame at the authored source dimensions")
    y, cb, cr = map(source_plane, frame.planes)
    with path.open("wb") as output:
        output.write(struct.pack("<II", frame.width, frame.height))
        output.write(y.tobytes())
        output.write(np.stack((cb, cr), axis=2).tobytes())


def decoded_planes(av, folder, scenes, selected):
    expected = defaultdict(list)
    output = {}
    for scene in scenes:
        expected[scene["sequence"]].append(scene)
    for label, sequence in expected.items():
        clip = folder / f"{label}.mp4"
        desired = {4 * index + 2: scene for index, scene in enumerate(sequence) if scene["name"] in selected}
        if not desired:
            continue
        digest = sha256(clip)
        with av.open(str(clip)) as stream:
            for index, frame in enumerate(stream.decode(video=0)):
                if index in desired:
                    if (frame.colorspace, frame.color_range, frame.color_primaries, frame.color_trc) != (1, 1, 1, 1):
                        raise ValueError(f"Unexpected BT.709 limited metadata in {clip.name}")
                    output[desired[index]["name"]] = (frame, {"clip_sha256": digest, "decoded_frame": index, "pts": frame.pts})
    if output.keys() != selected:
        raise ValueError("An expected decoded frame is missing")
    return output


def render(args, input_path, out, size, rgb_control=False):
    command = [str(args.runner), str(args.shader), str(input_path), str(out), *(str(value) for value in size)]
    if args.adapter:
        command.append(args.adapter)
    if rgb_control:
        command.append("--rgb-control")
    result = subprocess.run(command, capture_output=True, encoding="utf-8", errors="replace", timeout=95, check=False)
    if result.returncode:
        raise RuntimeError(f"{out.name} exited {result.returncode}\n{result.stderr}\n{result.stdout}")
    return json.loads(result.stdout)


def measure_fitted(root, run, reference, probes, name, scene, kind):
    left, top, right, bottom = run["video_rect"]
    overlay = run["overlay_rect"]
    images, results = {}, []
    overlay_x = overlay[2] - left
    overlay_y0, overlay_y1 = overlay[1] - top, overlay[3] - top
    # Exclude the receiver overlay and its metric stencil from candidate scores.
    ignored = np.s_[max(0, overlay_y0 - 5):overlay_y1 + 5, :overlay_x + 5]
    for area in (probes.keep_art, probes.edges, probes.texture, probes.glyph, probes.halo):
        area[ignored] = False
    ref_y = reference @ LUMA
    for method in METHODS:
        raw = root / f"{method}.rgba"
        output = Image.frombytes("RGBA", tuple(run["storage"]), raw.read_bytes())
        output.save(root / f"{method}.png")
        frame = output.crop((left, top, right, bottom)).convert("RGB")
        y = np.asarray(frame, dtype=np.float32) @ LUMA
        y[ignored] = ref_y[ignored]
        images[method] = frame
        results.append({"scene": name, "input": kind, "font_variant": scene["font_variant"], "model": method,
                        "output_rgba_sha256": sha256(raw), "metrics": measure(y, probes)})
    return images, results


def gate_checks(args):
    w, h = 320, 240
    y, x = np.indices((h, w))
    luma = (16 + ((x * 31 + y * 17) % 220)).astype(np.uint8)
    uv = np.empty((h // 2, w // 2, 2), dtype=np.uint8)
    uv[..., 0], uv[..., 1] = 96, 155
    gate = args.work / "gates"
    gate.mkdir()
    raw = gate / "signal.nv12"
    raw.write_bytes(struct.pack("<II", w, h) + luma.tobytes() + uv.tobytes())
    sizes = (("native100", (320, 240)), ("below125", (400, 300)), ("exact130", (416, 312)),
             ("above130", (419, 315)), ("within-one-axis", (440, 240)), ("exact200", (640, 480)))
    return {"signal_sha256": sha256(raw), "cases": [
        {"case": name, **render(args, raw, gate / name, size, rgb_control=name == "exact200")} for name, size in sizes]}


def study(args, av):
    from av.video.reformatter import ColorRange, Colorspace, VideoReformatter

    manifest = args.dataset / "manifest.json"
    scenes = json.loads(manifest.read_text(encoding="utf-8"))["scenes"]
    selected = set(args.scenes or (scene["name"] for scene in scenes))
    if not selected <= {scene["name"] for scene in scenes}:
        raise ValueError("Requested fixture is missing from the manifest")
    decoded = decoded_planes(av, args.encoded, scenes, selected) if args.encoded else {}
    converter = VideoReformatter()
    records, executions = [], []
    contact_art, contact_text = [], []
    for scene in scenes:
        name = scene["name"]
        if name not in selected:
            continue
        size = scene["width"], scene["height"]
        source = args.dataset / "source" / f"{name}.png"
        high = args.dataset / "reference" / f"{name}.png"
        glyph = args.dataset / "glyph-mask" / f"{name}.png"
        with Image.open(source) as original:
            rgb = av.VideoFrame.from_image(original.convert("RGB"))
        clean = converter.reformat(rgb, format="yuv420p", dst_colorspace=Colorspace.ITU709,
                                   src_color_range=ColorRange.JPEG, dst_color_range=ColorRange.MPEG, threads=1)
        conditions = [("clean-yuv", clean, {"source_sha256": sha256(source)})]
        if decoded:
            compressed, origin = decoded[name]
            conditions.append(("crf34-yuv", compressed, origin))
        with Image.open(high) as file:
            reference_image = file.convert("RGB")
        with Image.open(glyph) as file:
            mask = file.convert("L")
        reference = np.asarray(reference_image, dtype=np.float32)
        for condition, frame, identity in conditions:
            out = args.work / condition / name
            out.mkdir(parents=True)
            raw = out / "input.nv12"
            write_nv12(frame, raw, size)
            execution = render(args, raw, out, (size[0] * 2, size[1] * 2))
            executions.append({"scene": name, "input": condition, "nv12_sha256": sha256(raw),
                               "reference_sha256": sha256(high), **identity, **execution})
            probes = reference_probes(reference @ LUMA, scene["panel_y_reference_px"], mask)
            images, measured = measure_fitted(out, execution, reference, probes, name, scene, condition)
            records.extend(measured)
            images["reference"] = reference_image
            short_name = f"{name} | {condition}"
            contact_art.append((short_name, {key: image.crop(probes.artwork_crop) for key, image in images.items()}))
            contact_text.append((short_name, {key: image.crop(probes.text_crop) for key, image in images.items()}))
    labels = {"reference": "Original 2x reference", **METHODS}
    save_contact_sheet(args.work / "artwork.png", "API-387 receiver ArtCNN | artwork", contact_art, labels)
    save_contact_sheet(args.work / "dialogue.png", "API-387 receiver ArtCNN | dialogue", contact_text, labels)
    return {"dataset": str(args.dataset), "dataset_sha256": sha256(manifest), "executions": executions,
            "results": records, "means": summarize(records)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shader", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--pyav", type=Path)
    parser.add_argument("--dataset", type=Path)
    parser.add_argument("--encoded", type=Path)
    parser.add_argument("--adapter", help="Exact name reported by the Vulkan driver")
    parser.add_argument("--gates", action="store_true")
    parser.add_argument("--scenes", nargs="+")
    args = parser.parse_args()
    if not (args.gates or args.dataset):
        parser.error("Choose --gates, --dataset, or both")
    if args.dataset and not args.pyav:
        parser.error("--dataset requires --pyav")
    args.shader = args.shader.resolve(strict=True)
    args.runner = args.runner.resolve(strict=True)
    library = args.runner.with_name("libplacebo-387.dll")
    if sha256(args.shader) != ARTCNN_SHA256 or sha256(library) != PLACEBO_SHA256:
        raise ValueError("Shader or libplacebo DLL differs from the pinned receiver lab")
    args.work.mkdir(parents=True)
    report = {"schema": 1, "shader_sha256": ARTCNN_SHA256, "library_sha256": PLACEBO_SHA256,
              "runner_sha256": sha256(args.runner), "input_format": "two planes r8+rg8 as limited BT.709 left-sited NV12"}
    if args.gates:
        report["gates"] = gate_checks(args)
    if args.dataset:
        sys.path.insert(0, str(args.pyav.resolve(strict=True)))
        import av

        report["pyav_version"] = av.__version__
        report["artwork"] = study(args, av)
    target = args.work / "receiver-artcnn.json"
    target.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(target)


if __name__ == "__main__":
    main()
