"""Run an original 800×600 scene in the author's NScripter 3.07 Windows runtime."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
WORK = HERE.parents[1] / "work"
REVISION = "b4b8087193d4797f12294a3656d569891bd1f6c1"
SDK = WORK / "nscripter-sdk/official-307/実行ファイル／DLL"
BINARIES = {
    "nscr.exe": "4169cf5a817897394b42431aa184615ea938832a714243916ea85cd668e3fc2f",
    "nslua.dll": "317f5317c2ea2cb9e7975f36d8e72259071f0eb2b2d701d65e8b4998672edcd2",
}
CAPTION = "VN Engine Fixture [NScripter]"


def launch():
    workspace = WORK / "nscripter-fixture"
    workspace.mkdir(exist_ok=True)
    project = Path(tempfile.mkdtemp(prefix="run-", dir=workspace))
    for name, checksum in BINARIES.items():
        binary = SDK / name
        with binary.open("rb") as fp:
            if hashlib.file_digest(fp, "sha256").hexdigest() != checksum:
                raise ValueError(f"The official NScripter 3.07 binary changed: {name}")
        shutil.copyfile(binary, project / name)
    runpy.run_path(str(HERE / "launch-onscripter.py"))["create_scene"](
        project, HERE / "nscripter/00.txt", script_name="00.txt", script_encoding="cp932")
    working = project / "temporary"
    working.mkdir()
    exe = project / "nscr.exe"
    with (project / "stdout.txt").open("wb") as stdout, (project / "stderr.txt").open("wb") as stderr:
        proc = subprocess.Popen([str(exe)], cwd=project, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr,
                                env=dict(os.environ, TEMP=str(working), TMP=str(working)))
    return proc, {"pid": proc.pid, "executable": str(exe), "version": "3.07", "sha256": BINARIES["nscr.exe"],
                  "sdk_revision": REVISION, "work": str(project), "events": str(project / "events.jsonl"),
                  "caption": CAPTION}


if __name__ == "__main__":
    process, details = launch()
    print(json.dumps(details), flush=True)
    raise SystemExit(process.wait())
