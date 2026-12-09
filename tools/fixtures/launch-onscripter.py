"""Prepare and start the original scene in the pinned ONScripter SDL 1.2 build."""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SCENE = HERE / "onscripter"
FONT = Path(r"C:\Windows\Fonts\segoeui.ttf")
CAPTION = "VN Engine Fixture [ONScripter]"


def create_scene(work, scenario=SCENE / "0.txt", *, script_name="0.txt", script_encoding="ascii"):
    (work / script_name).write_text(scenario.read_text(encoding="utf-8"), encoding=script_encoding)
    shutil.copy2(SCENE / "system.lua", work / "system.lua")

    title_font = ImageFont.truetype(str(FONT), 26)
    body_font = ImageFont.truetype(str(FONT), 20)
    background = Image.new("RGB", (800, 600), "#324b69")
    draw = ImageDraw.Draw(background)
    draw.rectangle((0, 310, 799, 599), fill="#233c51")
    draw.ellipse((556, 78, 652, 174), fill="#edcc9a")
    for row in range(346, 508, 14):
        draw.line((24, row, 776, row), fill="#476f8b", width=2)
    draw.polygon([(324, 490), (533, 490), (476, 324), (402, 324)], fill="#987b68")
    draw.text((37, 28), "TIDE STATION", font=title_font, fill="#f6dec1")
    draw.text((37, 478), "An original scene for the SDL 1.2 input probe", font=body_font, fill="#a0c4d4")
    background.save(work / "harbor.bmp")

    choices = ((1, "LOOK", "#456781"), (5, "LISTEN", "#5d6f58"), (9, "WAIT", "#795c75"))
    for target, label, color in choices:
        button = Image.new("RGB", (104, 64), color)
        draw = ImageDraw.Draw(button)
        draw.rectangle((0, 0, 103, 63), outline="#e4cda6", width=2)
        draw.text((52, 32), label, anchor="mm", font=body_font, fill="#ffedd4")
        button.save(work / f"choice{target}.bmp")

    dialogue = ((0, "The morning ferry is late.", "#334b66"), (1, "There is a lamp beyond the pier.", "#456781"),
                (5, "Water strikes the wooden steps.", "#5d6f58"), (9, "The next bell will sound at dawn.", "#795c75"))
    for target, line, color in dialogue:
        frame = Image.new("RGB", (728, 66), color)
        draw = ImageDraw.Draw(frame)
        draw.rectangle((0, 0, 727, 65), outline="#c7dad8", width=2)
        draw.text((18, 21), line, font=body_font, fill="#fff0d7")
        frame.save(work / f"dialogue{target}.bmp")

    for name in ("uoncur", "uoffcur", "doncur", "doffcur", "cursor0", "cursor1"):
        arrow = Image.new("RGB", (20, 20), "black")
        vertices = [(3, 14), (10, 5), (17, 14)] if name.startswith("u") else [(3, 5), (17, 5), (10, 14)]
        ImageDraw.Draw(arrow).polygon(vertices, fill="#edcc9a" if "off" not in name else "#987b68")
        arrow.save(work / f"{name}.bmp")


def launch(executable):
    executable = Path(executable).resolve(strict=True)
    if executable.drive.upper() != "E:" or executable.name.lower() != "onscripter.exe":
        raise ValueError("use the pinned ONScripter fixture executable built on E")
    workspace = ROOT / "work" / "onscripter-fixture"
    workspace.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=workspace))
    create_scene(work)
    temporary = work / "temporary"
    temporary.mkdir()
    env = dict(os.environ, SDL_VIDEODRIVER="windib", SDL_AUDIODRIVER="dummy", SDL_STDIO_REDIRECT="0",
               TEMP=str(temporary), TMP=str(temporary))
    command = [str(executable), "--root", str(work), "--font", str(FONT), "--window"]
    with (work / "stdout.txt").open("wb") as stdout, (work / "stderr.txt").open("wb") as stderr:
        process = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr)
    with executable.open("rb") as file:
        sha = hashlib.file_digest(file, "sha256").hexdigest()
    return process, {"pid": process.pid, "work": str(work), "executable": str(executable), "sha256": sha,
                     "caption": CAPTION, "events": str(work / "events.jsonl"), "video_driver": "windib"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", required=True)
    args = parser.parse_args()
    process, details = launch(args.runtime)
    print(json.dumps(details), flush=True)
    return process.wait()


if __name__ == "__main__":
    raise SystemExit(main())
