"""Stage an original scene using the pinned MIT RPG Maker MV CoreScript and portable NW.js."""
import argparse
import hashlib
import json
import os
import runpy
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path, PurePosixPath

from PIL import Image, ImageDraw


HERE = Path(__file__).resolve().parent
WORK = HERE.parents[1] / "work"
TAG = "v1.3b"
COMMIT = "182e31449707ba7e406db0485c44c2a9d11e2dcd"
SHA256 = "aaaa574793007024f7daf74bd12f8480c89cfead9ca977077c41381f38407af5"
TITLE = "VN Engine Fixture [RPG Maker MV]"
LIBS = ("pixi", "pixi-tilemap", "pixi-picture", "fpsmeter", "lz-string", "iphone-inline-video.browser")
MODULES = ("rpg_core", "rpg_managers", "rpg_objects", "rpg_scenes", "rpg_sprites", "rpg_windows")
PALETTE = ("#243c54", "#225c55", "#584571", "#583c25", "#542f39")


def assemble(app):
    release_path = WORK / "mv-sdk" / f"mv-corescript-{COMMIT}.zip"
    with release_path.open("rb") as file:
        if hashlib.file_digest(file, "sha256").hexdigest() != SHA256:
            raise ValueError("unexpected SHA-256 for the pinned RPG Maker MV CoreScript")
    prefix = f"corescript-{COMMIT}/"
    (app / "js" / "libs").mkdir(parents=True)
    scripts = []
    with zipfile.ZipFile(release_path) as release:
        (app / "LICENSE-CoreScript.txt").write_bytes(release.read(prefix + "LICENSE"))
        for name in LIBS:
            relative = f"js/libs/{name}.js"
            (app / relative).write_bytes(release.read(prefix + relative))
            scripts.append(relative)
        for name in MODULES:
            references = json.loads(release.read(prefix + name + ".json"))
            contents = []
            for reference in references:
                parts = PurePosixPath(reference).parts
                if len(parts) != 3 or parts[:2] != ("js", name) or not parts[-1].endswith(".js"):
                    raise ValueError(f"unexpected upstream core component {reference}")
                contents.append(release.read(prefix + reference))
            relative = f"js/{name}.js"
            (app / relative).write_bytes(b"\n".join(contents) + b"\n")
            scripts.append(relative)
    tags = "\n".join(f'<script src="{relative}"></script>' for relative in [*scripts, "scene.js"])
    (app / "scene.html").write_text(
        f'<!doctype html>\n<html lang="en">\n<meta charset="utf-8">\n<title>{TITLE}</title>\n'
        '<style>@font-face{font-family:GameFont;src:local("Segoe UI")}body{margin:0;background:#111b29}</style>\n'
        f"<body>\n{tags}\n</body>\n</html>\n", encoding="utf-8")

    resources = app / "img" / "system"
    resources.mkdir(parents=True)
    skin = Image.new("RGBA", (192, 192))
    draw = ImageDraw.Draw(skin)
    draw.rectangle((0, 0, 95, 95), fill="#1c3446")
    draw.rectangle((96, 0, 191, 95), outline="#b8d4d0", width=2)
    draw.rectangle((96, 96, 143, 143), fill="#496c7a", outline="#bedfdf", width=2)
    for index in range(32):
        left, top = 96 + (index % 8) * 12, 144 + (index // 8) * 12
        draw.rectangle((left, top, left + 11, top + 11), fill="#e6f0ed")
    skin.save(resources / "Window.png")
    # The original number-input subwindow initializes its sprite even when it is disabled.
    Image.new("RGBA", (288, 96)).save(resources / "ButtonSet.png")
    Image.new("RGBA", (1, 1)).save(resources / "Loading.png")


def prepare():
    runs = WORK / "mv-fixture"
    runs.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="run-", dir=runs))
    app = run / "scene"
    shutil.copytree(HERE / "rpgmaker-mv", app)
    assemble(app)
    package = {
        "name": "vn-upscaler-rpgmaker-mv-fixture",
        "main": "boot.html",
        "chromium-args": "--disable-background-networking --disable-component-update --disable-sync "
                         "--no-first-run --no-default-browser-check --disable-background-timer-throttling "
                         "--disable-renderer-backgrounding --disable-backgrounding-occluded-windows",
        "window": {"title": "VN Engine Fixture [MV launcher]", "show": False, "focus": False},
    }
    (app / "package.json").write_text(json.dumps(package, indent=2) + "\n", encoding="utf-8")
    return run


def launch(run, renderer, hidden=False, foreground=False, native_frame=False):
    nw = runpy.run_path(str(HERE / "run-tyrano.py"))
    executable = nw["NW_ROOT"] / nw["NW_NAME"] / "nw.exe"
    if not executable.is_file():
        executable = nw["prepare_nw"]()
    if nw["digest"](executable) != nw["NW_EXE_SHA256"]:
        raise ValueError("unexpected portable NW.js executable SHA-256")
    profile = run / "profile"
    profile.mkdir()
    trace = run / "events.jsonl"
    log = run / "chromium.log"
    env = dict(os.environ, VN_MV_TRACE=str(trace), VN_MV_PROFILE=str(profile),
               VN_MV_RENDERER=renderer, VN_MV_HIDDEN=str(int(hidden)), VN_MV_FOREGROUND=str(int(foreground)),
               VN_MV_NATIVE_FRAME=str(int(native_frame)))
    for name, leaf in (("APPDATA", "appdata"), ("LOCALAPPDATA", "localappdata"), ("TEMP", "temp"), ("TMP", "temp")):
        location = run / leaf
        location.mkdir(exist_ok=True)
        env[name] = str(location)
    child = subprocess.Popen(
        [str(executable), "--mixed-context", f"--user-data-dir={profile}", "--enable-logging", f"--log-file={log}",
         str(run / "scene")],
        cwd=run, env=env, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    return child, {"work": str(run), "profile": str(profile), "events": str(trace), "log": str(log),
                   "executable": str(executable), "pid": child.pid, "caption": TITLE, "renderer_requested": renderer,
                   "corescript_tag": TAG, "corescript_commit": COMMIT, "corescript_source_sha256": SHA256,
                   "native_frame": native_frame}


def events(file):
    if not file.is_file():
        return []
    # The final append can race this reader. Leave a partial line for the next read.
    lines = file.read_text(encoding="utf-8").splitlines(keepends=True)
    return [json.loads(line) for line in lines if line.endswith("\n")]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--foreground", action="store_true")
    parser.add_argument("--native-frame", action="store_true")
    parser.add_argument("--renderer", choices=("canvas", "webgl"), default="webgl")
    args = parser.parse_args()
    run = prepare()
    if args.prepare_only:
        print(run)
        return 0
    _, details = launch(run, args.renderer, foreground=args.foreground, native_frame=args.native_frame)
    print(json.dumps(details), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
