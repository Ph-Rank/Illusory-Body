"""Run the original Ren'Py fixture in an isolated work directory."""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work"
RUNTIME = WORK / "renpy-sdk" / "renpy-8.6.2-windows"
SOURCE = Path(__file__).resolve().parent / "renpy" / "game" / "script.rpy"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lint", action="store_true")
    parser.add_argument("--wait", action="store_true")
    parser.add_argument("--layout", choices=("standard", "scope"), default="standard")
    parser.add_argument("--duration", default=0, type=int, metavar="SECONDS")
    args = parser.parse_args()
    if not 0 <= args.duration <= 3600:
        parser.error("--duration must be between 0 and 3600 seconds")

    executable = RUNTIME / "lib" / "py3-windows-x86_64" / "python.exe"
    if not executable.is_file():
        raise SystemExit("Prepare the verified SDK with prepare-renpy.py")
    runs = WORK / "renpy-fixture"
    runs.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="run-", dir=runs))
    game = run / "game"
    game.mkdir()
    shutil.copyfile(SOURCE, game / SOURCE.name)
    shutil.copyfile(SOURCE.with_name("scope.rpy"), game / "scope.rpy")
    sys.path.insert(0, str(ROOT / "tools/visual_bench"))
    from fixtures import draw_character, draw_environment, draw_sky
    width, height = (1024, 576) if args.layout == "scope" else (800, 600)
    artwork = draw_sky(width, height, 0.12)
    draw_environment(artwork, 0.12, 1)
    draw_character(artwork, 1)
    artwork.save(game / "fixture-harbor.png")
    save = run / "saves"
    save.mkdir()
    event_log = run / "events.jsonl"

    child_env = dict(os.environ)
    child_env["RENPY_PATH_TO_SAVES"] = str(save)
    child_env["RENPY_DISABLE_SOUND"] = "1"
    child_env["VN_FIXTURE_LOG"] = str(event_log)
    child_env["VN_FIXTURE_DURATION"] = str(args.duration)
    child_env["VN_FIXTURE_LAYOUT"] = args.layout
    child_env["PYTHONDONTWRITEBYTECODE"] = "1"
    command = "lint" if args.lint else "run"
    with (run / "console.log").open("wb") as log:
        child = subprocess.Popen(
            [str(executable), str(RUNTIME / "renpy.py"), str(run), command],
            cwd=run, env=child_env, stdout=log, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
    print(json.dumps({
        "version": "8.6.2",
        "pid": child.pid,
        "executable": str(executable),
        "work": str(run),
        "events": str(event_log),
    }), flush=True)
    if args.wait or args.lint:
        try:
            result = child.wait(timeout=args.duration + 25 if args.duration or args.lint else None)
        except subprocess.TimeoutExpired:
            child.terminate()
            child.wait(timeout=5)
            raise SystemExit(f"Fixture did not exit on time. See {run}")
        print((run / "console.log").read_text(encoding="utf-8-sig", errors="replace"))
        return result
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
