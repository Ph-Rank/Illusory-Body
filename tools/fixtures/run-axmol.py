"""Launch the locally built Axmol fixture in a private E-drive directory."""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
CAPTION = "VN Engine Fixture [Axmol]"
EXE = "VnAxmolFixture.exe"


def launch(runtime, background=False):
    runtime = Path(runtime).resolve(strict=True)
    if runtime.drive.upper() != "E:" or ROOT.drive.upper() != "E:" or runtime.name != EXE:
        raise ValueError(f"expected the locally built {EXE} on E")
    if not (runtime.parent / "axslc").is_dir():
        raise ValueError("the Axmol fixture requires its locally compiled shader directory")

    workspace = ROOT / "work" / "axmol-fixture"
    workspace.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=workspace))
    executable = Path(shutil.copy2(runtime, work / EXE))
    for dll in runtime.parent.glob("*.dll"):
        shutil.copy2(dll, work / dll.name)
    shutil.copytree(runtime.parent / "axslc", work / "axslc")
    scratch = work / "temporary"
    scratch.mkdir()
    env = dict(os.environ, TEMP=str(scratch), TMP=str(scratch))
    with executable.open("rb") as file:
        digest = hashlib.file_digest(file, "sha256").hexdigest()
    command = [str(executable)]
    if background:
        command.append("--background")
    with (work / "stdout.txt").open("wb") as stdout, (work / "stderr.txt").open("wb") as stderr:
        process = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr)
    return process, {"pid": process.pid, "work": str(work), "executable": str(executable), "sha256": digest,
                     "caption": CAPTION, "events": str(work / "events.jsonl"),
                     "backend": str(work / "render-backend.txt"), "background": background}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", required=True)
    parser.add_argument("--background", action="store_true")
    args = parser.parse_args()
    process, details = launch(args.runtime, args.background)
    print(json.dumps(details), flush=True)
    return process.wait()


if __name__ == "__main__":
    raise SystemExit(main())
