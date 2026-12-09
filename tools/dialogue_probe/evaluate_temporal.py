# SPDX-License-Identifier: GPL-3.0-only
"""Compare temporal ROI retention on original clean and locally coded storyboards."""

import argparse
from dataclasses import asdict
from fractions import Fraction
import hashlib
import itertools
import json
from pathlib import Path
from statistics import median
import subprocess
import sys
from time import perf_counter

import numpy as np
from PIL import Image, ImageDraw

from proposal import Box, ink_masks, overlap
from temporal_fixtures import fixtures
from temporal_tracker import Region, Sample, Tracker


PERIOD_MS = 150
MODES = ("stateless", "quorum", "guarded")


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Detector:
    def __init__(self, command, work):
        self.command = command
        self.buffer = work / "input.bgra"
        self.cache = {}
        self.durations = []

    def sample(self, image, polarity, index):
        raw = image.tobytes()
        key = digest(raw), image.size, polarity
        if key not in self.cache:
            width, height = image.size
            self.buffer.write_bytes(image.convert("RGBA").tobytes("raw", "BGRA"))
            result = subprocess.run([str(self.command), str(width), str(height), str(width * 4),
                                     polarity, str(self.buffer), "--detect"],
                                    capture_output=True, text=True, timeout=15, check=False)
            if result.returncode:
                raise RuntimeError(f"Native detector failed: {result.stderr[:500]}")
            raw_result = json.loads(result.stdout)
            regions = tuple(Region(Box(*item["box"]), item["layout"]) for item in raw_result["candidates"])
            begin = perf_counter()
            _, strong = ink_masks(image, polarity)
            gray = np.asarray(image.convert("L"))[::3, ::3]
            highlights = float(np.percentile(gray, 99))
            self.durations.append({"native_detector_ms": raw_result["cpu_ms"],
                                   "python_anchor_mask_and_highlights_ms": (perf_counter() - begin) * 1000})
            self.cache[key] = (regions, strong, highlights, raw_result["reason"])
        regions, strong, highlights, reason = self.cache[key]
        return Sample(index, index * PERIOD_MS, image.size, regions, strong, highlights), reason, key[0]


def encode_segment(av, frames, output):
    from av.video.reformatter import ColorRange, Colorspace, VideoReformatter

    converter = VideoReformatter()
    width, height = frames[0].size
    converter_cache = {}
    with av.open(str(output), "w") as container:
        track = container.add_stream("libx264", rate=20)
        track.width, track.height = width, height
        track.pix_fmt = "yuv420p"
        track.codec_context.thread_count = 1
        track.codec_context.colorspace = track.codec_context.color_range = 1
        track.codec_context.color_primaries = track.codec_context.color_trc = 1
        track.options = {"preset": "veryfast", "tune": "zerolatency", "crf": "34",
                         "x264-params": "colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=off"}
        for index, image in enumerate(frames):
            if id(image) not in converter_cache:
                converter_cache[id(image)] = converter.reformat(av.VideoFrame.from_image(image), format="yuv420p",
                    dst_colorspace=Colorspace.ITU709, src_color_range=ColorRange.JPEG, dst_color_range=ColorRange.MPEG,
                    dst_color_primaries=1, dst_color_trc=1, threads=1)
            yuv = converter_cache[id(image)]
            for tick in range(3):
                yuv.pts = index * 3 + tick
                yuv.time_base = Fraction(1, 20)
                for packet in track.encode(yuv):
                    container.mux(packet)
        for packet in track.encode():
            container.mux(packet)
    converted = []
    with av.open(str(output)) as container:
        for index, decoded in enumerate(container.decode(video=0)):
            if index % 3 != 1:
                continue
            actual_period = Fraction(decoded.pts) * decoded.time_base
            if (decoded.colorspace, decoded.color_range, decoded.format.name) != (1, 1, "yuv420p") or actual_period != Fraction(index, 20):
                raise ValueError(f"Unexpected coded time or color in {output.name}")
            converted.append(converter.reformat(decoded, format="rgb24", src_colorspace=Colorspace.ITU709,
                src_color_range=ColorRange.MPEG, dst_color_range=ColorRange.JPEG, threads=1).to_image())
    if len(converted) != len(frames):
        raise ValueError(f"Unexpected sample count in {output.name}")
    return converted


def coded(av, storyboard, target):
    groups = itertools.groupby((frame.image for frame in storyboard.frames), key=lambda image: image.size)
    result, clips = [], []
    for group, (size, images) in enumerate(groups):
        path = target / f"{storyboard.name}-part{group}.mp4"
        frames = list(images)
        result.extend(encode_segment(av, frames, path))
        clips.append({"name": path.name, "sha256": digest(path.read_bytes()), "size": size, "sample_count": len(frames)})
    return result, clips


def covered(selection, target):
    common = overlap(selection.box, target.box)
    return common >= .97 * target.box.area and selection.box.area <= 2.30 * target.box.area


def covers_exactly(selection, target):
    return overlap(selection.box, target.box) == target.box.area and selection.box.area <= 2.30 * target.box.area


def row(selection):
    return {"box": selection.box.pixels(), "layout": selection.layout}


def guard_checks():
    old = Region(Box(28, 162, 158, 199), "adv")
    next_region = Region(Box(178, 61, 291, 109), "choices")
    first_extension = Region(Box(27, 160, 180, 199), "adv")
    creeping_extension = Region(Box(27, 160, 195, 199), "adv")
    size = (320, 240)
    old_mask = np.zeros(size[::-1], dtype=bool)
    old_mask[171:176, 45:140:2] = True
    old_mask[185:192, 45:140:2] = True
    blank = np.zeros_like(old_mask)

    def sample(index, ms, candidates, mask=old_mask, dimensions=size):
        return Sample(index, ms, dimensions, tuple(candidates), mask, 160)

    track = Tracker(old, simulate_acceptance=True)
    assert track.step(sample(0, 0, [old])).selection == old
    first = sample(1, 150, [next_region], blank)
    assert track.step(first).pending_samples == 1
    for _ in range(12):
        assert track.step(first).pending_samples == 1
    assert track.step(sample(2, 1000, [next_region], blank)).pending_samples == 1
    assert track.step(sample(3, 1150, [next_region], blank)).pending_samples == 2
    assert track.step(sample(4, 1300, [old, next_region], blank)).pending_samples == 0
    for index in range(5, 8):
        assert track.step(sample(index, 1300 + (index - 4) * 150, [next_region], blank)).selection == old
    assert track.step(sample(8, 1900, [next_region], blank)).action == "retarget"
    wrong_size = sample(9, 2050, [old], None, (640, 480))
    assert track.step(wrong_size).reason == "capture geometry changed"

    bound = Tracker(old, simulate_acceptance=True)
    assert bound.step(sample(0, 0, [old], blank)).selection == old
    assert bound.step(sample(1, 150, [old])).selection == old
    for index in range(2, 6):
        decision = bound.step(sample(index, index * 150, [first_extension]))
    assert decision.action == "refine" and decision.selection.box.right == first_extension.box.right
    for index in range(6, 13):
        decision = bound.step(sample(index, index * 150, [creeping_extension]))
        assert decision.selection.box.right == first_extension.box.right and decision.action == "hold"
    preview_only = Tracker(old)
    assert preview_only.step(sample(0, 0, [old])).selection == old
    for index in range(1, 5):
        offered = preview_only.step(sample(index, index * 150, [next_region], blank))
        assert offered.selection == old
    assert offered.proposed == next_region and preview_only.selection == old
    invalid_box = Region(Box(-1, 10, 281, 150), "adv")
    assert preview_only.step(sample(5, 750, [invalid_box])).reason == "rectangle outside the observed viewport"
    assert preview_only.step(sample(6, 900, [next_region], blank[:5])).reason == "ink mask geometry differs"
    return ["duplicate samples", "gap reset", "ambiguous reset", "quorum plus dwell", "geometry freeze",
            "late anchor", "no cumulative ROI growth", "advice retains acknowledged selection",
            "malformed observations abstain"]


def track(scenario, source, detector, condition):
    trackers = {name: Tracker(scenario.start, name, simulate_acceptance=True) for name in MODES}
    per_mode_step_ms = {name: [] for name in MODES}
    timeline = []
    for index, (frame, image) in enumerate(zip(scenario.frames, source, strict=True)):
        sample, instant_reason, frame_hash = detector.sample(image, scenario.polarity, index)
        outcomes = {}
        for name, tracker in trackers.items():
            begin = perf_counter()
            decision = tracker.step(sample)
            per_mode_step_ms[name].append((perf_counter() - begin) * 1000)
            # A codec or duplicate notification cannot be counted as a fresh modal observation.
            duplicate = tracker.step(sample)
            assert duplicate.selection == decision.selection and duplicate.reason == "duplicate or out-of-order sample"
            outcomes[name] = {"selection": row(decision.selection), "action": decision.action, "reason": decision.reason,
                              "pending": decision.pending_samples, "covers_authored_target": covered(decision.selection, frame.target),
                              "exact_authored_bounds_contained": covers_exactly(decision.selection, frame.target)}
        timeline.append({"time_ms": sample.time_ms, "segment": frame.segment, "legitimate_move": frame.move_is_expected,
                         "authored_target": row(frame.target), "frame_sha256": frame_hash, "size": image.size,
                         "detector": instant_reason, "options": [row(c) for c in sample.candidates],
                         "highlights": sample.highlights, "decisions": outcomes})
    summary = {}
    for method in MODES:
        called = [record for record in timeline if record["decisions"][method]["action"] != "hold"]
        wrong = [record for record in called if not record["decisions"][method]["covers_authored_target"]]
        move = [record for record in timeline if record["legitimate_move"]]
        accepted = [record for record in move if record["decisions"][method]["covers_authored_target"]]
        exact = [record for record in move if record["decisions"][method]["exact_authored_bounds_contained"]]
        summary[method] = {
            "updates": len(called),
            "false_lock_events": len(wrong),
            "false_lock_frames_when_selection_should_be_retained": sum(not row["decisions"][method]["covers_authored_target"]
                for row in timeline if not row["legitimate_move"]),
            "target_acquisition_ms": accepted[0]["time_ms"] - move[0]["time_ms"] if accepted else None,
            "exact_authored_bounds_acquisition_ms": exact[0]["time_ms"] - move[0]["time_ms"] if exact else None,
            "legitimate_move_expected": bool(move),
            "target_covered_on_final_frame": timeline[-1]["decisions"][method]["covers_authored_target"],
            "state_machine_ms_median": median(per_mode_step_ms[method]),
        }
    return {"scenario": scenario.name, "condition": condition, "polarity": scenario.polarity, "initial": row(scenario.start),
            "summary": summary, "timeline": timeline}


def preview(path, records):
    cell = (335, 208)
    result = Image.new("RGB", (cell[0] * 3, cell[1] * len(records)), (22, 25, 33))
    labels = ImageDraw.Draw(result)
    for index, (image, timeline) in enumerate(records):
        for index2, (method, decision) in enumerate(timeline["decisions"].items()):
            image_width, image_height = image.size
            thumb = image.resize((320, 173), Image.Resampling.BILINEAR)
            draw = ImageDraw.Draw(thumb)
            for box, color in ((timeline["authored_target"]["box"], (246, 201, 84)),
                               (decision["selection"]["box"], (57, 238, 181))):
                draw.rectangle(tuple(round(value * axis / size) for value, axis, size in
                                     zip(box, (320, 173, 320, 173), (image_width, image_height) * 2, strict=True)),
                               outline=color, width=2)
            x, y = cell[0] * index2 + 7, cell[1] * index
            result.paste(thumb, (x, y + 29))
            labels.text((x, y + 4), f"{method}: {decision['reason'][:43]}", fill=(228, 237, 242))
            labels.text((x, y + 16), timeline["segment"][:53], fill=(154, 169, 197))
    result.save(path)


def example_index(timeline):
    for method in reversed(MODES):
        for index, sample in enumerate(timeline):
            if not sample["legitimate_move"] and not sample["decisions"][method]["covers_authored_target"]:
                return index
    for index, sample in enumerate(timeline):
        decision = sample["decisions"]["guarded"]
        if decision["reason"] == "capture geometry changed" or (sample["legitimate_move"] and decision["action"] != "hold"):
            return index
    return len(timeline) - 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("originals", "visual", "controls", "runner", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--pyav", type=Path)
    parser.add_argument("--scenarios", nargs="+")
    args = parser.parse_args()
    started = perf_counter()
    state_checks = guard_checks()
    args.work.mkdir(parents=True)
    detector = Detector(args.runner.resolve(strict=True), args.work)
    datasets = fixtures(args.originals, args.visual, args.controls)
    if args.scenarios:
        findings = set(args.scenarios)
        datasets = [case for case in datasets if case.name in findings]
        if {case.name for case in datasets} != findings:
            parser.error("Unknown temporal scenario")
    av = None
    if args.pyav:
        sys.path.insert(0, str(args.pyav.resolve(strict=True)))
        import av
        videos = args.work / "coded"
        videos.mkdir()
    outcomes, pictured, evidence = [], [], []
    for case in datasets:
        clean = [frame.image for frame in case.frames]
        clean_result = track(case, clean, detector, "clean")
        outcomes.append(clean_result)
        timeline = clean_result["timeline"]
        representative = example_index(timeline)
        pictured.append((clean[representative], clean_result["timeline"][representative]))
        if av:
            frames, clips = coded(av, case, videos)
            coded_result = track(case, frames, detector, "crf34_bt709")
            coded_result["clips"] = clips
            outcomes.append(coded_result)
        evidence.append(case.name)
        print(case.name, flush=True)
    preview(args.work / "timeline-examples.png", pictured)
    metrics = {k: median(d[k] for d in detector.durations) for k in detector.durations[0]}
    report = {"schema": 1, "native_detector_sha256": digest(args.runner.read_bytes()), "period_ms": PERIOD_MS,
              "verification_wall_s": perf_counter() - started, "native_distinct_rasters": len(detector.cache),
              "median_cpu_when_uncached": metrics, "pyav_version": av.__version__ if av else None,
              "state_checks": state_checks, "storyboards": evidence, "cases": outcomes}
    out = args.work / "temporal-dialogue.json"
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
