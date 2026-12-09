"""Build and run the original map scene with xsystem4, an open System 4 runtime."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from zipfile import ZipFile

from PIL import Image, ImageDraw, ImageFont


FIXTURES = Path(__file__).resolve().parent
WORK = FIXTURES.parents[1] / "work"
SDK = WORK / "xsystem4-sdk"
PACKAGES = {
    "xsystem4": ("1.0.0", "ff460aaf40a3869e7fc7f316fdda7e6e62781247ecd457d77261d42c9bd67f6c", "xsystem4-debug.exe"),
    "alice-tools": ("0.13.0", "894c72e31135fc34c845671803e899f0085f8e2aedd3e8b3fa0232acc4361c25", "alice.exe"),
}


def prepare_package(name):
    version, expected, executable = PACKAGES[name]
    prefix = f"{name}-{version}"
    archive = SDK / name / (prefix + ".zip")
    with archive.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != expected:
            raise ValueError(f"unexpected upstream archive: {archive}")
    output = SDK / name / prefix
    with ZipFile(archive) as package:
        for entry in package.infolist():
            member = Path(entry.filename)
            if not member.parts or member.parts[0] != prefix or entry.is_dir():
                continue
            relative = member.relative_to(prefix)
            if name == "alice-tools" and len(relative.parts) > 1:
                continue
            target = (output / relative).resolve()
            if not target.is_relative_to(output) or member.drive or ".." in member.parts:
                raise ValueError(f"invalid archive member: {member}")
            target.parent.mkdir(parents=True, exist_ok=True)
            with package.open(entry) as source, target.open("wb") as destination:
                shutil.copyfileobj(source, destination)
    return output / executable


def font(size, *, cjk=False):
    folder = Path(os.environ["WINDIR"]) / "Fonts"
    names = ("msyh.ttc", "msgothic.ttc", "YuGothM.ttc") if cjk else ("segoeui.ttf", "tahoma.ttf")
    for name in names:
        if (folder / name).is_file():
            return ImageFont.truetype(str(folder / name), size)
    raise RuntimeError(f"missing a fixture font from {names}")


def draw_art(output):
    image = Image.new("RGB", (800, 600), "#162933")
    draw = ImageDraw.Draw(image)
    title_font, label_font, small = font(35), font(18), font(14)
    draw.text((43, 24), "Tide chart", font=title_font, fill="#faf5da")
    draw.text((49, 77), "HARBOUR SURVEY  /  NORTH CHANNEL", font=small, fill="#a6c1bd")
    draw.rounded_rectangle((45, 109, 747, 475), 7, fill="#24495a", outline="#a6bbb3", width=2)
    coast = [(48, 114), (292, 114), (238, 170), (254, 215), (208, 260), (232, 307),
             (170, 330), (135, 405), (95, 427), (48, 455)]
    draw.polygon(coast, fill="#76826b")
    draw.line(coast[1:], fill="#c1bc92", width=4)
    for column in range(4):
        for row in range(3):
            x, y = 48 + 174 * column, 112 + 120 * row
            draw.rectangle((x, y, x + 173, y + 119), outline="#789794")
            draw.text((x + 10, y + 8), f"{'ABCD'[column]}{row + 1}", font=small, fill="#e8e9d5")
    route = [(135, 172), (309, 292), (483, 172), (657, 412)]
    draw.line(route, fill="#ceaa6f", width=3)
    for x, y in route:
        draw.ellipse((x - 6, y - 6, x + 6, y + 6), fill="#f0d294", outline="#1b424d", width=2)
    draw.text((48, 496), "Drag the boat to a chart square.", font=label_font, fill="#f6ecd5")
    draw.text((48, 535), "Right click or Space: logbook      Wheel: turn page", font=small, fill="#a8c5c1")
    image.save(output / "map.png")
    token = Image.new("RGBA", (60, 46))
    boat = ImageDraw.Draw(token)
    boat.polygon([(3, 25), (56, 25), (44, 39), (14, 39)], fill="#e5a56e", outline="#453a38", width=2)
    boat.polygon([(28, 3), (28, 24), (10, 23)], fill="#eee7ca", outline="#9ea99a")
    boat.line([(31, 4), (31, 34)], fill="#4c4945", width=2)
    token.save(output / "token.png")
    report = Image.new("RGBA", image.size)
    sheet = ImageDraw.Draw(report)
    sheet.rectangle((24, 24, 775, 563), fill=(13, 23, 36, 163))
    ink = font(26, cjk=True)
    for index, line in enumerate(("北港值班簿", "雾还没有散去。潮水正沿着旧航道慢慢退回。",
                                  "船长把手指停在地图中央，那里标着一座灯塔。",
                                  "「看，西边的航标亮了。」", "二层甲板传来脚步声。",
                                  "我把最后一行坐标抄进日志，合上了本子。")):
        sheet.text((52 + (index % 2) * 14, 46 + index * 80), line, font=ink,
                   fill="#efe8cf", stroke_width=1, stroke_fill="#273c46")
    report.save(output / "report.png")


def launch(duration, build_only, check):
    tools = {name: SDK / name / f"{name}-{version}" / exe for name, (version, _, exe) in PACKAGES.items()}
    if not all(path.is_file() for path in tools.values()):
        raise SystemExit("Prepare the pinned releases with --prepare first.")
    runs = WORK / "xsystem4-fixture"
    runs.mkdir(exist_ok=True)
    project = Path(tempfile.mkdtemp(prefix="chart-", dir=runs))
    for source in (FIXTURES / "xsystem4").iterdir():
        shutil.copyfile(source, project / source.name)
    output = project / "run"
    output.mkdir()
    (project / "duration.jaf").write_text(f"const int duration_ms = {duration * 1000};\n", encoding="ascii")
    with (project / "compiler.log").open("wb") as log:
        result = subprocess.run([str(tools["alice-tools"]), "project", "build", "scene.pje"], cwd=project,
                                stdout=log, stderr=subprocess.STDOUT, timeout=20)
    if result.returncode or not (output / "chart.ain").is_file():
        details = (project / "compiler.log").read_text(encoding="utf-8", errors="replace")
        raise RuntimeError(f"alice build exited with {result.returncode}; {project}\n{details}")
    shutil.copyfile(project / "System40.ini", output / "System40.ini")
    draw_art(output)
    info = {"engine": "xsystem4", "version": PACKAGES["xsystem4"][0], "work": str(project),
            "events": str(project / "engine.log"), "executable": str(tools["xsystem4"])}
    if not build_only:
        with (project / "engine.log").open("wb") as log:
            command = [str(tools["xsystem4"]), "--nodebug", "--save-folder", str(output / "save"), str(output)]
            # The Windows release loads GLSL and its fonts relative to its working
            # directory. SACT2 separately resolves our artwork against System40.ini.
            child = subprocess.Popen(command, cwd=tools["xsystem4"].parent, stdout=log, stderr=subprocess.STDOUT,
                                     creationflags=subprocess.CREATE_NO_WINDOW)
        info["pid"] = child.pid
        if check:
            try:
                code = child.wait(timeout=duration + 6)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait(timeout=3)
                raise RuntimeError(f"xsystem4 did not close the original scene: {project}")
            log = (project / "engine.log").read_text(encoding="utf-8", errors="replace")
            if code or "VN_CHART ready" not in log or "VN_CHART closed" not in log:
                raise RuntimeError(f"xsystem4 exited with {code}: {project}\n{log[-1000:]}")
            info["closed"] = True
    print(json.dumps(info), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare", action="store_true")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--build-only", action="store_true")
    mode.add_argument("--check", action="store_true", help="Verify startup and scene-controlled exit")
    parser.add_argument("--duration", type=int, default=60)
    args = parser.parse_args()
    if args.prepare:
        print(json.dumps({key: str(prepare_package(key)) for key in PACKAGES}))
    elif 1 <= args.duration <= 600:
        launch(args.duration, args.build_only, args.check)
    else:
        parser.error("--duration must be between 1 and 600 seconds")


if __name__ == "__main__":
    main()
