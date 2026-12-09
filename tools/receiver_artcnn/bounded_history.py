"""Re-score real NVENC receiver sequences with bounded temporal luma adjustments."""

import argparse
import json
from pathlib import Path
import struct

import numpy as np
from PIL import Image

from dialogue_sequence import AUTHOR, COUNT, NATIVE, OUTPUT, authored_frames, local_max, luma, middle_sample
from mobile_paths import ORIGINALS, REPO
from run_matrix import sha256
from fixtures import font_pair


LIMITS = (1, 2, 4)
HOLD_PHASES = {"first-hold", "second-hold"}


def receiver_inputs(base, take):
    clip = Path(take["selected"]["video"]).resolve(strict=True)
    if not clip.is_relative_to(base):
        raise ValueError("recorded codec source is outside the donor report")
    prefix = clip.parent
    decoded = prefix / "decoded.nv12"
    rendered = prefix / "rendered/artcnn.y"
    if (sha256(clip) != take["video_sha256"] or sha256(decoded) != take["decoded_sha256"] or
            sha256(rendered) != take["renderer"]["artcnn_sha256"]):
        raise ValueError("the recorded codec sequence or its decoded pixels changed")
    with decoded.open("rb") as data:
        if struct.unpack("<II", data.read(8)) != NATIVE:
            raise ValueError("expected the original native NV12 raster")
    nv12 = np.memmap(decoded, mode="r", dtype=np.uint8, offset=8, shape=(COUNT, NATIVE[1] * 3 // 2, NATIVE[0]))
    output = np.memmap(rendered, mode="r", dtype=np.uint8, shape=(COUNT, OUTPUT[1], OUTPUT[0]))
    return nv12[:, :NATIVE[1], :], output


def measure(author, source, upscaled):
    methods = ("artcnn", "motion-guarded", *(f"bounded-{limit}" for limit in LIMITS),
               *(f"guarded-bounded-{limit}" for limit in LIMITS))
    panels = ("held-drift", "new-glyph", "removed-glyph")
    all_samples = {method: {name: [0.0, 0] for name in panels} for method in methods}
    extremes = {method: {"max_pixel_change": 0, "worst_new_frame_increase": 0.0} for method in methods}
    past_source, past_video = [], []
    prior_reference = prior_mask = None
    previous_error = {}
    for i, (phase, frame, ink, top) in enumerate(author):
        reference = luma(frame.resize(OUTPUT, Image.Resampling.LANCZOS)).astype(np.int16)
        mask = np.asarray(ink.resize(OUTPUT, Image.Resampling.BOX)) >= 140
        dialogue = np.arange(OUTPUT[1])[:, None] >= (top * OUTPUT[1] // AUTHOR[1])
        received = upscaled[i].astype(np.int16)
        input_y = np.asarray(Image.fromarray(source[i]).resize(OUTPUT, Image.Resampling.BILINEAR), dtype=np.int16)
        outcomes = dict.fromkeys(methods, received)
        if len(past_video) == 2:
            shift = middle_sample(received, *past_video) - received
            delta = np.maximum(np.abs(input_y - past_source[0]), np.abs(input_y - past_source[1]))
            eligible = (local_max(delta) <= 8) & dialogue
            outcomes["motion-guarded"] = received + np.where(eligible, shift, 0)
            for limit in LIMITS:
                change = np.clip(shift, -limit, limit)
                outcomes[f"bounded-{limit}"] = received + np.where(dialogue, change, 0)
                outcomes[f"guarded-bounded-{limit}"] = received + np.where(eligible, change, 0)

        if prior_reference is not None:
            stayed = mask & prior_mask & (np.abs(reference - prior_reference) <= 1)
            new = mask & ~prior_mask
            removed = prior_mask & ~mask
            baseline = float(np.mean(np.abs(received[new] - reference[new]))) if np.any(new) else None
            for method, output in outcomes.items():
                error = output - reference
                regions = {"new-glyph": (np.abs(error), new), "removed-glyph": (np.abs(error), removed)}
                if phase in HOLD_PHASES:
                    regions["held-drift"] = (np.abs(error - previous_error[method]), stayed)
                for name, (signal, area) in regions.items():
                    count = int(np.count_nonzero(area))
                    if count:
                        total = float(np.sum(signal[area], dtype=np.float64))
                        all_samples[method][name][0] += total
                        all_samples[method][name][1] += count
                        if name == "new-glyph":
                            extremes[method]["worst_new_frame_increase"] = max(
                                extremes[method]["worst_new_frame_increase"], total / count - baseline)
                extremes[method]["max_pixel_change"] = max(extremes[method]["max_pixel_change"],
                                                             int(np.max(np.abs(output - received))))

        for method, output in outcomes.items():
            previous_error[method] = output - reference
        prior_reference, prior_mask = reference, mask
        past_source, past_video = (past_source + [input_y])[-2:], (past_video + [received])[-2:]

    results = {}
    for method, samples in all_samples.items():
        if "bounded" in method and extremes[method]["max_pixel_change"] > int(method.rpartition("-")[2]):
            raise AssertionError("a temporal output exceeded its configured luma change limit")
        results[method] = {name: {"mean": total / count if count else None, "sample_count": count}
                           for name, (total, count) in samples.items()}
        results[method].update(extremes[method])
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path, help="Existing NVENC dialogue report with matching raw frames")
    parser.add_argument("--output", required=True, type=Path, help="New work-study directory")
    args = parser.parse_args()
    source = args.input.resolve(strict=True)
    target = args.output.resolve()
    if not source.is_relative_to(REPO / "work") or source.name != "codec-dialogue.json" or target.parent.parent != REPO / "work":
        parser.error("keep the existing codec report and new output under the E-drive project work directory")
    donor = json.loads(source.read_text(encoding="utf-8"))
    fonts = font_pair(None, None)
    authored_files = [[image.name, sha256(image)] for image in ORIGINALS]
    font_ids = [[font.name, sha256(font)] for font in fonts]
    if donor["author_assets"] != authored_files or donor["fonts"] != font_ids:
        raise ValueError("author assets and fonts differ from those used in the recorded source")
    target.mkdir(parents=True)
    report = {"donor_report": str(source), "donor_sha256": sha256(source), "luma_change_limits": LIMITS,
              "renderer_reused": True, "cases": []}
    sequences = {}
    for case in donor["cases"]:
        style = case["font"]
        if style not in sequences:
            sequences[style] = list(authored_frames(fonts, style == "bitmap"))
        for take in case["encodings"]:
            print(style, case["h264_request_kbps"], take["codec"], flush=True)
            original, enhanced = receiver_inputs(source.parent, take)
            report["cases"].append({"font": style, "baseline_kbps": case["h264_request_kbps"], "codec": take["codec"],
                                    "payload_kbps": take["selected"]["payload_kbps"],
                                    "scores": measure(sequences[style], original, enhanced)})
            (target / "bounded-history.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
