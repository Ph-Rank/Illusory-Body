"""Measure codec-specific damage and isolated stock filtering on original VN text."""

import argparse
from fractions import Fraction
import json
from pathlib import Path
import re
import shutil
import sys

import numpy as np
from PIL import Image, ImageFilter

from artwork_metrics import gradient, measure, reference_probes
from artwork_suite import save_contact_sheet
from codec_text_fixtures import prepare
from compare_upscalers import candidate_paths
from effectlab import render, sha256, stage_effect


CODECS = (("crf23_420", "yuv420p", 23), ("crf34_420", "yuv420p", 34), ("crf34_444", "yuv444p", 34))
LUMA = np.asarray([.2126, .7152, .0722], dtype=np.float32)
LOCAL_VARIANTS = {"guided-luma": (.85, 0.0), "guided-color": (.85, 1.0)}


def encode(dataset: Path, work: Path, scenes: list[dict], pyav: Path) -> dict:
    sys.path.insert(0, str(pyav.resolve(strict=True)))
    import av
    from av.video.reformatter import ColorRange, Colorspace, VideoReformatter

    for name in ("chroma420", *(label for label, _, _ in CODECS)):
        (work / name).mkdir(parents=True)
    converter = VideoReformatter()
    frame_rate, dwell = 30, 4

    def yuv_frame(image, fmt):
        return converter.reformat(av.VideoFrame.from_image(image), format=fmt,
                                  dst_colorspace=Colorspace.ITU709, src_color_range=ColorRange.JPEG,
                                  dst_color_range=ColorRange.MPEG, dst_color_primaries=1, dst_color_trc=1, threads=1)

    def rgb_frame(frame):
        return converter.reformat(frame, format="rgb24", src_colorspace=Colorspace.ITU709,
                                  src_color_range=ColorRange.MPEG, dst_color_range=ColorRange.JPEG, threads=1).to_image()

    encodes = []
    for scene in scenes:
        key = scene["name"]
        source = dataset / "source" / f"{key}.png"
        with Image.open(source) as file:
            image = file.convert("RGB")
        yuv = yuv_frame(image, "yuv420p")
        conversion = work / "chroma420" / source.name
        rgb_frame(yuv).save(conversion)
        encodes.append({"scene": key, "condition": "chroma420", "decoded_sha256": sha256(conversion)})
        for name, format_name, quality in CODECS:
            clip = work / name / f"{key}.mp4"
            with av.open(str(clip), "w") as output:
                stream = output.add_stream("libx264", rate=frame_rate)
                stream.width, stream.height = image.size
                stream.pix_fmt = format_name
                stream.codec_context.thread_count = 1
                stream.codec_context.colorspace = 1
                stream.codec_context.color_range = 1
                stream.codec_context.color_primaries = 1
                stream.codec_context.color_trc = 1
                stream.options = {"preset": "veryfast", "tune": "zerolatency", "crf": str(quality),
                                  "x264-params": "colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=off"}
                frame = yuv_frame(image, format_name)
                for tick in range(dwell):
                    frame.pts = tick
                    frame.time_base = Fraction(1, frame_rate)
                    for packet in stream.encode(frame):
                        output.mux(packet)
                for packet in stream.encode():
                    output.mux(packet)
            decoded = work / name / source.name
            with av.open(str(clip)) as input_file:
                frames = list(input_file.decode(video=0))
                if len(frames) != dwell:
                    raise ValueError(f"Unexpected frame count in {clip.name}")
                frame = frames[dwell // 2]
                if (frame.colorspace, frame.color_range, frame.format.name) != (1, 1, format_name):
                    raise ValueError(f"BT.709 limited or chroma sampling changed in {clip.name}")
                rgb_frame(frame).save(decoded)
            encodes.append({"scene": key, "condition": name, "decoded_sha256": sha256(decoded), "clip_sha256": sha256(clip),
                            "clip_bytes": clip.stat().st_size, "pixel_format": format_name, "crf": quality})
    return {"av_release": av.__version__, "av_libraries": av.library_versions,
            "codec": "libx264, BT.709 limited, 30 Hz, four still frames per source", "samples": encodes}


def read_rgb(path: Path) -> np.ndarray:
    with Image.open(path) as file:
        return np.asarray(file.convert("RGB"), dtype=np.float32)


def score(actual: np.ndarray, reference: np.ndarray, bare: np.ndarray, mask: Image.Image) -> dict:
    alpha = np.asarray(mask)
    strong = alpha >= 192
    thin = (alpha >= 24) & ~strong
    outside = alpha == 0
    halo = (np.asarray(mask.filter(ImageFilter.MaxFilter(9))) > 0) & outside
    truth, observed, back = (x @ LUMA for x in (reference, actual, bare))
    delta = observed - truth
    color_error = (actual - observed[..., None]) - (reference - truth[..., None])

    def average(metric, selected):
        return float(metric[selected].mean()) if np.any(selected) else None

    t_dx, t_dy = gradient(truth)
    i_dx, i_dy = gradient(observed)
    strength = np.hypot(t_dx, t_dy)
    edge_mark = (alpha > 0) & (strength >= 6)
    directed = (t_dx * i_dx + t_dy * i_dy) / np.maximum(strength, 1e-6)
    ideal_separation = np.abs(truth - back)
    contrast_ratio = np.abs(observed - back) / np.maximum(ideal_separation, 1)
    return {"core_luma_mae": average(np.abs(delta), strong), "thin_luma_mae": average(np.abs(delta), thin),
            "core_chroma_mae": average(np.abs(color_error), strong), "thin_chroma_mae": average(np.abs(color_error), thin),
            "halo_bright_mae": average(np.maximum(0, delta), halo), "halo_dark_mae": average(np.maximum(0, -delta), halo),
            "halo_chroma_mae": average(np.abs(color_error), halo),
            "text_gradient_error": average(np.abs(directed - strength), edge_mark),
            "text_gradient_ratio": average(directed / np.maximum(strength, 1e-6), edge_mark),
            "core_relative_contrast": average(contrast_ratio, strong & (ideal_separation >= 12))}


def target(dataset: Path, scene: dict, scale: int):
    path = f"{scene['name']}.png"
    w, h = scene["width"] * scale, scene["height"] * scale

    def source(key, mode):
        with Image.open(dataset / key / path) as image:
            return image.convert(mode).resize((w, h), Image.Resampling.BOX)

    # At 1x use the same two BOX stages that produced the stored clean source.
    reference = source("source" if scale == 1 else "reference", "RGB")
    bare = source("background", "RGB")
    mask = source("glyph-mask", "L")
    return np.array(reference, dtype=np.float32), np.array(bare, dtype=np.float32), mask, reference


def encoded_metrics(dataset, codec, scenes):
    results = []
    for scene in scenes:
        ref, bare, mask, _ = target(dataset, scene, 1)
        for condition in ("chroma420", *(label for label, _, _ in CODECS)):
            path = codec / condition / f"{scene['name']}.png"
            results.append({"scene": scene["name"], "condition": condition, "bitmap": scene["bitmap"],
                            "metrics": score(read_rgb(path), ref, bare, mask)})
    return results


def smoothstep(lo, hi, signal):
    t = np.clip((signal - lo) / (hi - lo), 0, 1)
    return t * t * (3 - 2 * t)


def roi_extent(scene):
    x0, y0, x1, y1 = scene["glyph_bounds_source"]
    width, height = scene["size"]
    return max(0, x0 - 10), max(0, y0 - 8), min(width, x1 + 10), min(height, y1 + 8)


def guided_cpu(frame: np.ndarray, roi, sigma_strength, color_strength):
    rgb = frame / 255.
    height, width = rgb.shape[:2]
    x0, y0, x1, y1 = roi
    area = rgb[y0:y1, x0:x1]
    y_at = area @ LUMA
    low = y_at.copy()
    high = y_at.copy()
    estimate = np.zeros_like(area)
    total = np.zeros_like(y_at)
    full = np.pad(rgb, ((2, 2), (2, 2), (0, 0)), mode="edge")
    for dy in range(-2, 3):
        for dx in range(-2, 3):
            sample = full[y0 + dy + 2:y1 + dy + 2, x0 + dx + 2:x1 + dx + 2]
            ys = sample @ LUMA
            low = np.minimum(low, ys)
            high = np.maximum(high, ys)
            similarity = np.maximum(0, 1 - abs(ys - y_at) * (255. / 23.))
            weight = similarity ** 2 / (1 + dx * dx + dy * dy)
            total += weight
            estimate += sample * weight[..., None]
    change = estimate / total[..., None] - area
    luma = change @ LUMA
    preserve = 1 - .8 * smoothstep(22. / 255, 74. / 255, high - low)
    luma_delta = np.clip(luma, -4. / 255, 4. / 255) * preserve * sigma_strength
    chroma = change - luma[..., None]
    chroma_delta = chroma * (np.minimum(1, (8. / 255) / np.maximum(np.max(abs(chroma), axis=2), 1e-6))
                             * color_strength)[..., None]
    px = np.arange(x0, x1) + .5
    py = np.arange(y0, y1) + .5
    distance = np.minimum(np.minimum(px - x0, x1 - px)[None, :], np.minimum(py - y0, y1 - py)[:, None])
    w = smoothstep(0, 4, distance)
    restored = np.rint(np.clip(area + w[..., None] * (luma_delta[..., None] + chroma_delta), 0., 1.) * 255.)
    result = frame.copy()
    result[y0:y1, x0:x1] = restored
    return result


def branch_source(template: Path, generated: Path, scene: dict, luma_strength: float, chroma_strength: float):
    width, height = scene["size"]
    left, top, right, bottom = roi_extent(scene)
    params = {"textLeft": left / width, "textTop": top / height, "textRight": right / width, "textBottom": bottom / height,
              "lumaStrength": luma_strength, "chromaStrength": chroma_strength}
    code = template.read_text(encoding="utf-8")
    for parameter, value in params.items():
        pattern = rf"(//!PARAMETER\n//!DEFAULT )[^\n]+(\n//!MIN [^\n]+\n//!MAX [^\n]+\n//!STEP [^\n]+\nfloat {parameter};)"
        code, count = re.subn(pattern, lambda match: f"{match.group(1)}{value:.10f}{match.group(2)}", code)
        if count != 1:
            raise ValueError(f"Unexpected declaration for {parameter}")
    generated.write_text(code, encoding="utf-8")
    return generated


def outside_matches(changed, original, rect, scale=1, halo=0) -> bool:
    height, width = changed.shape[:2]
    x0, y0, x1, y1 = rect
    x0, y0 = max(0, scale * (x0 - halo)), max(0, scale * (y0 - halo))
    x1, y1 = min(width, scale * (x1 + halo)), min(height, scale * (y1 + halo))
    delta = np.any(changed != original, axis=-1)
    delta[y0:y1, x0:x1] = False
    return not bool(np.any(delta))


def compare_filters(root: Path, original_runner: Path, dataset, codec, scenes, work, conditions):
    runner = Path(shutil.copy2(original_runner, work / "EffectLab.exe"))
    effects = root / "src/Effects"
    candidates = candidate_paths(root, root)
    model = "cunny-4x16"
    program = work / "programs"
    shader, companions = candidates[model]
    identity = stage_effect(program / model, shader, effects, companions)
    stock = {variant: stage_effect(program / variant, effects / "Anime4K" / name, effects)
             for variant, name in (("stock-mean", "Anime4K_Denoise_Bilateral_Mean.hlsl"),
                                   ("stock-median", "Anime4K_Denoise_Bilateral_Median.hlsl"))}
    generated = work / "generated"
    generated.mkdir()
    template = root / "tools/upscale_research/effects/DialogueBilateral.hlsl"
    all_cases = []
    previews = {variant: [] for variant in conditions}
    local = {}
    for scene in scenes:
        name = scene["name"]
        local[name] = {variant: stage_effect(program / name / variant,
            branch_source(template, generated / f"{name}-{variant}.hlsl", scene, *strength), effects)
            for variant, strength in LOCAL_VARIANTS.items()}
        w, h = scene["size"]
        high, high_bare, high_mask, reference = target(dataset, scene, 2)
        low, low_bare, low_mask, _ = target(dataset, scene, 1)
        artwork = reference_probes(high @ LUMA, scene["panel_y_reference_px"], high_mask)
        extent = roi_extent(scene)
        for condition in conditions:
            src = (dataset / "source" if condition == "clean" else codec / condition) / f"{name}.png"
            output = work / "renders" / condition / name
            output.mkdir(parents=True)
            base = output / "stock-cunny.png"
            base_run = render(runner, program / model, src, base, (2 * w, 2 * h), "native")
            baseline = read_rgb(base)
            input_pixels = read_rgb(src)
            images = {"reference": reference, "stock-cunny": Image.fromarray(baseline.astype(np.uint8))}
            all_cases.append({"scene": name, "condition": condition, "bitmap": scene["bitmap"], "method": "stock-cunny",
                              "source": score(input_pixels, low, low_bare, low_mask),
                              "double": score(baseline, high, high_bare, high_mask),
                              "artwork": measure(baseline @ LUMA, artwork), "model_run": base_run})
            for method in (*stock, *LOCAL_VARIANTS):
                filter_program = program / name / method if method in LOCAL_VARIANTS else program / method
                filtered = output / f"{method}.png"
                filter_run = render(runner, filter_program, src, filtered, (w, h), "native")
                scaled = output / f"{method}-cunny.png"
                model_run = render(runner, program / model, filtered, scaled, (2 * w, 2 * h), "native")
                current = read_rgb(filtered)
                doubled = read_rgb(scaled)
                record = {"scene": name, "condition": condition, "bitmap": scene["bitmap"], "method": method,
                          "source": score(current, low, low_bare, low_mask),
                          "double": score(doubled, high, high_bare, high_mask),
                          "artwork": measure(doubled @ LUMA, artwork), "filter_run": filter_run, "model_run": model_run}
                if method in LOCAL_VARIANTS:
                    expected = guided_cpu(input_pixels, extent, *LOCAL_VARIANTS[method])
                    peak = float(np.max(np.abs(expected - current)))
                    if peak > 1 or not outside_matches(current, input_pixels, extent) or not outside_matches(doubled, baseline, extent, 2, 6):
                        raise ValueError(f"Local branch or its CuNNy halo disagrees for {name}/{condition}/{method}")
                    record["local_proof"] = {"cpu_max_code": peak, "outside_1x_exact": True, "outside_model_halo_exact": True}
                images[method] = Image.fromarray(doubled.astype(np.uint8))
                all_cases.append(record)
            previews[condition].append((name, {method: image.crop(artwork.text_crop) for method, image in images.items()}))
    names = {"reference": "Reference", "stock-cunny": "CuNNy", "stock-mean": "Anime4K Mean + CuNNy",
             "stock-median": "Anime4K Median + CuNNy", "guided-luma": "ROI luma + CuNNy", "guided-color": "ROI color + CuNNy"}
    for condition, rows in previews.items():
        save_contact_sheet(work / f"contact-{condition}.png", f"CJK and H.264 denoising | {condition}", rows, names)
    return {"runner_sha256": sha256(runner), "model": identity, "stock": stock, "generated": local, "cases": all_cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--pyav", type=Path)
    parser.add_argument("--prepare", action="store_true")
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--encoded", type=Path)
    parser.add_argument("--conditions", nargs="+", choices=("clean", "chroma420", *(label for label, _, _ in CODECS)),
                        default=("clean", "crf34_420"))
    parser.add_argument("--scenes", nargs="+", help="Optional subset of authored scene identifiers")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    work = args.work.resolve()
    work.mkdir(parents=True)
    dataset = args.dataset.resolve()
    scenes = (prepare(root, dataset) if args.prepare else
              json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))["scenes"])
    if args.scenes:
        scenes = [scene for scene in scenes if scene["name"] in args.scenes]
        if {scene["name"] for scene in scenes} != set(args.scenes):
            parser.error("The requested scene is absent from the dataset")
    codec = args.encoded.resolve(strict=True) if args.encoded else work / "encoded"
    if not args.encoded and not args.pyav:
        parser.error("--pyav is required when encoding the corpus")
    metadata = None if args.encoded else encode(dataset, codec, scenes, args.pyav)
    report = {"schema": 1, "dataset_sha256": sha256(dataset / "manifest.json"),
              "encoding": metadata, "codec_damage": encoded_metrics(dataset, codec, scenes)}
    if args.runner:
        report["filters"] = compare_filters(root, args.runner.resolve(strict=True), dataset, codec, scenes, work, args.conditions)
    out = work / "codec-text.json"
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
