"""Score original visual-novel scenes through the application's D3D11 effects."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

from benchmark import FEATHER_PIXELS, compare, write_json


PRESETS = ("cunny", "cunny-fast", "dialogue-clamp", "dialogue-bilinear",
           "lanczos", "fsrcnnx-lineart", "anime4k-small")


def digest(path: Path) -> str:
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def run(runner: Path, dataset: Path, assets: Path, output: Path, samples: int, precision: str) -> None:
    dataset = dataset.resolve(strict=True)
    assets = assets.resolve(strict=True)
    runner = runner.resolve(strict=True)
    output = output.resolve()
    output.mkdir(parents=True)
    scratch = output / "compiler"
    shutil.copytree(assets, scratch / "effects")
    (scratch / ".vn-effect-lab").touch(exist_ok=False)
    images = {preset: output / "frames" / preset for preset in PRESETS}
    for folder in images.values():
        folder.mkdir(parents=True)
    report = {
        "runner": str(runner), "runner_sha256": digest(runner), "precision": precision,
        "dataset_manifest_sha256": digest(dataset / "manifest.json"),
        "shaders": {path.relative_to(assets).as_posix(): digest(path)
                    for path in sorted(assets.rglob("*")) if path.suffix in (".hlsl", ".hlsli")},
        "cases": [],
    }
    summary = output / "effect-execution.json"
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    for index, scene in enumerate(manifest["scenes"]):
        name = scene["name"]
        order = index % len(PRESETS)
        for preset in PRESETS[order:] + PRESETS[:order]:
            source = dataset / "source" / f"{name}.png"
            target = images[preset] / source.name
            command = [str(runner), str(scratch), preset, str(source), str(target),
                       "0", "0", str(samples), precision]
            if preset.startswith("dialogue-"):
                command.extend(str(value) for value in scene["dialogue"])
            result = subprocess.run(command, capture_output=True, encoding="utf-8", errors="replace",
                                    timeout=90, check=False)
            entry = {"preset": preset, "scene": name, "source_sha256": digest(source),
                     "returncode": result.returncode}
            report["cases"].append(entry)
            if result.returncode:
                entry.update(stdout=result.stdout, stderr=result.stderr)
                write_json(summary, report)
                raise RuntimeError(f"{name}/{preset} failed. See {summary}")
            entry.update(output_sha256=digest(target), execution=json.loads(result.stdout))
            write_json(summary, report)
    compare(dataset, output / "scores", None, FEATHER_PIXELS, True,
            {f"d3d11-{preset}": folder for preset, folder in images.items()})


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--effects", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="New output directory.")
    parser.add_argument("--samples", type=int, choices=range(0, 201), metavar="0–200", default=0)
    parser.add_argument("--precision", choices=("native", "fp32"), default="native")
    options = parser.parse_args()
    run(options.runner, options.dataset, options.effects, options.out, options.samples, options.precision)


if __name__ == "__main__":
    main()
