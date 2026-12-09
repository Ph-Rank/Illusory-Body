"""Confirm that an OBS recording used the patched D3D11 NVENC input path."""

import argparse
import hashlib
import json
from pathlib import Path
import re


ADAPTER = re.compile(r"VN probe selected OBS render LUID (\d+),(-?\d+) \(vendor ([0-9a-fA-F]+)\)")
INPUTS = re.compile(r"VN probe passed (\d+) D3D11 textures to the NVENC input path")


def digest(file):
    with file.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def local(raw):
    path = Path(raw).resolve(strict=True)
    if path.drive.casefold() != "e:":
        raise ValueError("Use the isolated E-drive results and module receipt")
    return path


def audit(module, run_log, result):
    receipt = json.loads((module.parent / "build.json").read_text(encoding="utf-8"))
    decoded = json.loads(result.read_text(encoding="utf-8"))
    shell_log = run_log.read_text(encoding="utf-8-sig")
    names = ADAPTER.findall(shell_log)
    input_counts = [int(value) for value in INPUTS.findall(shell_log)]
    binary = digest(module)
    if binary != receipt["dll_sha256"] or binary != decoded["encoder_module_sha256"]:
        raise ValueError("The build receipt and encoded clip disagree on the module bytes")
    if decoded["status"] != "pass" or not decoded["encoder"].endswith("-texture"):
        raise ValueError("No passing recording requested the texture route")
    expected = decoded["adapter"]
    if [(int(low), int(high), int(vendor, 16)) for low, high, vendor in names] != [
        (expected["low_luid"], expected["high_luid"], expected["vendor"])
    ]:
        raise ValueError("The encoder did not select the same hardware as the exact scaler and OBS renderer")
    if len(input_counts) != 1 or input_counts[0] < 40 or "falling back to non-texture encoder" in shell_log.lower():
        raise ValueError("The D3D11 encoder did not process enough frames itself")
    file = local(decoded["file"])
    if file.parent != result.parent or digest(file) != decoded["decoded"]["sha256"]:
        raise ValueError("The verified recording bytes changed")
    return {"status": "pass", "codec": decoded["decoded"]["codec"], "gpu_texture_inputs": input_counts[0],
            "independently_decoded_frames": decoded["decoded"]["frames"], "nvidia_module_sha256": binary,
            "log": str(run_log), "report": str(result), "recording_sha256": decoded["decoded"]["sha256"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("module", "log", "result"):
        parser.add_argument(f"--{flag}", type=local, required=True)
    args = parser.parse_args()
    try:
        print(json.dumps(audit(args.module, args.log, args.result), indent=2))
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
