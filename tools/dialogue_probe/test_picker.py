# SPDX-License-Identifier: GPL-3.0-only
"""Check the real dialogue picker message handler on a hidden, owned HWND_MESSAGE."""

import argparse
import json
from pathlib import Path
import subprocess

from PIL import Image

from evaluate import file_sha
from proposal import suggest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "visual-bench", "originals", "proposal-controls", "holdout-variants", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    args = parser.parse_args()
    runner = args.runner.resolve(strict=True)
    work = args.work.resolve()
    work.mkdir(parents=True)
    light = args.originals / "source/cg1_rain_platform_4x3_aa.png"
    dark = args.proposal_controls / "dark_2_navy_textured.png"
    multiple = args.visual_bench / "source/adv43_choice.png"
    empty = args.proposal_controls / "cg1_rain_platform_4x3_no_text.png"
    inexact = args.holdout_variants / "unseen-1-near-duplicate.png"
    cases = {
        "T_then_enter": (light, "light", "single", "enter"),
        "Shift_T_then_enter": (dark, "dark", "single", "enter"),
        "multiple_keep_draft": (multiple, "light", "ambiguous", "enter"),
        "no_text_keep_draft": (empty, "light", "absent", "enter"),
        "inexact_grid_keep_draft": (inexact, "light", "absent", "enter"),
        "4k_keep_draft": (None, "light", "unsupported", "enter"),
        "escape_does_not_apply": (light, "light", "single", "escape"),
        "enter_before_async_result": (light, "light", "single", "immediate"),
        "repeat_does_not_request": (light, "light", "single", "repeat"),
    }
    results = {}
    for name, (source, polarity, expectation, action) in cases.items():
        box = []
        if source is None:
            width, height = 3840, 2160
            input_path = "-"
        else:
            with Image.open(source) as image:
                width, height = image.size
                result = suggest(image, polarity)
                if expectation == "single":
                    if not result["proposal"]:
                        raise ValueError(f"Expected a stable single proposal for {name}")
                    if action not in ("repeat", "immediate"):
                        box = result["proposal"]["box"]
                elif result["proposal"]:
                    raise ValueError(f"The review oracle proposed a region for {name}")
                input_path = work / f"{name}.bgra"
                input_path.write_bytes(image.convert("RGBA").tobytes("raw", "BGRA"))
        command = [str(runner), str(input_path), str(width), str(height), polarity, expectation, action, *map(str, box)]
        execution = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=10,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        record = (json.loads(execution.stdout) if execution.returncode == 0
                  else {"pass": False, "error": execution.stderr.strip()})
        results[name] = {"expected_box": box or None, "fixture_sha256": file_sha(source) if source else None, **record}
    report = work / "result.json"
    report.write_text(json.dumps({"scope": "in-process WM_KEYDOWN only, no visible window or physical input",
                                  "runner_sha256": file_sha(runner), "cases": results}, indent=2) + "\n", encoding="utf-8")
    print(report)
    return 0 if all(row["pass"] for row in results.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
