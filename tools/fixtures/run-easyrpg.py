"""Generate and run an original branching scene with official EasyRPG Player."""
import argparse
import hashlib
import json
import os
import struct
import subprocess
import tempfile
import zipfile
from pathlib import Path
from xml.etree import ElementTree as ET

from PIL import Image, ImageDraw


ROOT = Path(__file__).resolve().parents[2]
SDK = ROOT / "work" / "easyrpg-sdk"
CAPTION = "VN Engine Fixture [EasyRPG]"
WINDOW_TITLE = CAPTION + " - EasyRPG Player"
PALETTE = ("#324c68", "#695759", "#495b6e", "#4b6553")
RUNTIMES = {
    "x86": ("easyrpg-player-0.8.1.1-windows.zip", 6714717,
            "ce38bacb365a576b6109da922c3e4754abcb72d397a765304d28f24edb0959ec"),
    "x64": ("easyrpg-player-0.8.1.1-windows-x64.zip", 7682908,
            "49590bd595f60cd3a2833f9bea7dcb4b2f90b9a0d86ebf57423378fcdd50cd88"),
}
SCENES = (("Opening", "THE BEACON LOG", "Read a report before sunrise."),
          ("Answer1", "WAVE REPORT", "The western channel has cleared."),
          ("Answer2", "LAMP REPORT", "The beacon stayed lit through the storm."),
          ("Answer3", "WIND REPORT", "A quiet wind arrives from the south."))


def fields(parent, **values):
    for key, value in values.items():
        ET.SubElement(parent, key).text = str(value)
    return parent


def save_xml(root, filename):
    ET.indent(root)
    ET.ElementTree(root).write(filename, encoding="utf-8", xml_declaration=True)


def build_project(project):
    project.mkdir()
    (project / "RPG_RT.ini").write_text(
        f"[RPG_RT]\nGameTitle={CAPTION}\nFullPackageFlag=1\n", encoding="ascii", newline="\n")
    root = ET.Element("LDB")
    database = ET.SubElement(root, "Database")
    actor = ET.SubElement(ET.SubElement(database, "actors"), "Actor", id="1")
    fields(actor, name="Harbor Clerk", initial_level=1, final_level=50)
    chipset = ET.SubElement(ET.SubElement(database, "chipsets"), "Chipset", id="1")
    fields(chipset, name="Original blank tiles", chipset_name="HarborTiles",
           passable_data_lower=" ".join(["15"] * 162), passable_data_upper=" ".join(["15"] * 144),
           terrain_data=" ".join(["1"] * 162))
    terrain = ET.SubElement(ET.SubElement(database, "terrains"), "Terrain", id="1")
    fields(terrain, name="Harbor floor")
    system = ET.SubElement(ET.SubElement(database, "system"), "System")
    fields(system, ldb_id=2000, system_name="HarborWindow", party="1")
    save_xml(root, project / "EASY_RT.edb")

    root = ET.Element("LMT")
    tree = ET.SubElement(root, "TreeMap")
    maps = ET.SubElement(tree, "maps")
    fields(ET.SubElement(maps, "MapInfo", id="0"), name="Beacon Log", parent_map=0, type=0)
    fields(ET.SubElement(maps, "MapInfo", id="1"), name="Beacon desk", parent_map=0, type=1)
    fields(tree, tree_order="0 1", active_node=1)
    fields(ET.SubElement(ET.SubElement(tree, "start"), "Start"), party_map_id=1, party_x=10, party_y=6)
    save_xml(root, project / "EASY_RT.emt")

    root = ET.Element("LMU")
    game_map = ET.SubElement(root, "Map")
    fields(game_map, chipset_id=1, width=20, height=15,
           lower_layer=" ".join(["5000"] * 300), upper_layer=" ".join(["10000"] * 300))
    event = ET.SubElement(ET.SubElement(game_map, "events"), "Event", id="1")
    fields(event, name="Story", x=0, y=0)
    page = ET.SubElement(ET.SubElement(event, "pages"), "EventPage", id="1")
    fields(page, trigger=3)
    commands = ET.SubElement(page, "event_commands")

    def command(code, indent=0, caption="", params=()):
        fields(ET.SubElement(commands, "EventCommand"), code=code, indent=indent,
               string=caption, parameters=" ".join(map(str, params)))

    # Use original RPG Maker-compatible picture, dialogue, and choice commands.
    picture = (1, 0, 160, 120, 0, 100, 0, 0, 100, 100, 100, 100, 0, 0)
    command(11110, caption="Opening", params=picture)
    command(12210)
    command(10110, 1, "Which beacon report should we read?")
    command(10140, 1, params=(0,))
    for index, label in enumerate(("Waves", "Lamp", "Wind")):
        command(20140, 1, label, (index,))
        command(11110, 2, f"Answer{index + 1}", picture)
    command(20141, 1)
    command(22210)
    save_xml(root, project / "Map0001.emu")


def build_images(project):
    for directory in ("ChipSet", "System", "Picture"):
        (project / directory).mkdir()
    blank = Image.new("P", (480, 256))
    blank.putpalette([0] * 768)
    blank.save(project / "ChipSet" / "HarborTiles.png", transparency=0)

    system = Image.new("RGB", (160, 80), "#283e52")
    draw = ImageDraw.Draw(system)
    for index in range(20):
        x, y = 80 + (index % 10) * 8, 48 + (index // 10) * 8
        draw.rectangle((x, y, x + 7, y + 7), fill="#f4deba")
    draw.rectangle((0, 0, 31, 31), outline="#cdb17d", width=2)
    draw.rectangle((32, 0, 63, 31), outline="#e9c98e", width=2)
    system.convert("P", palette=Image.Palette.ADAPTIVE).save(project / "System" / "HarborWindow.png")

    for (name, heading, line), color in zip(SCENES, PALETTE, strict=True):
        image = Image.new("RGB", (320, 240), color)
        draw = ImageDraw.Draw(image)
        draw.rectangle((40, 38, 290, 141), outline="#eccea4", width=2)
        draw.ellipse((228, 67, 260, 99), fill="#efcd92")
        draw.line((43, 122, 254, 122), fill="#dad1bb", width=2)
        draw.text((47, 56), heading, fill="#fff1d5")
        draw.text((47, 88), line, fill="#fff1d5")
        image.convert("P", palette=Image.Palette.ADAPTIVE).save(project / "Picture" / f"{name}.png")


def prepare(architecture):
    if ROOT.drive.upper() != "E:":
        raise ValueError("the original EasyRPG fixture workspace must be on E")
    filename, size, expected = RUNTIMES[architecture]
    archive = SDK / filename
    with archive.open("rb") as file:
        if archive.stat().st_size != size or hashlib.file_digest(file, "sha256").hexdigest() != expected:
            raise ValueError(f"unexpected EasyRPG release file: {archive}")
    workspace = ROOT / "work" / "easyrpg-fixture"
    workspace.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"{architecture}-", dir=workspace))
    executable = work / "Player.exe"
    with zipfile.ZipFile(archive) as package:
        runtime = package.read("Player.exe")
    header = struct.unpack_from("<I", runtime, 0x3C)[0]
    expected_machine = 0x014C if architecture == "x86" else 0x8664
    if (runtime[:2] != b"MZ" or runtime[header:header + 4] != b"PE\x00\x00"
            or struct.unpack_from("<H", runtime, header + 4)[0] != expected_machine):
        raise ValueError("the official package executable did not match its architecture")
    executable.write_bytes(runtime)
    project = work / "game"
    build_project(project)
    build_images(project)
    for directory in ("config", "save", "temporary"):
        (work / directory).mkdir()
    return {"work": str(work), "executable": str(executable), "architecture": architecture, "caption": WINDOW_TITLE,
            "log": str(work / "engine.log"), "input": str(work / "input.txt"), "release_sha256": expected,
            "executable_sha256": hashlib.sha256(runtime).hexdigest()}


def launch(architecture, headless=False, background=False):
    details = prepare(architecture)
    work = Path(details["work"])
    env = dict(os.environ, TEMP=str(work / "temporary"), TMP=str(work / "temporary"))
    if headless:
        env.update(SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software", SDL_AUDIODRIVER="dummy")
    command = [details["executable"], "--project-path", str(work / "game"), "--config-path", str(work / "config"),
               "--save-path", str(work / "save"), "--log-file", details["log"], "--record-input", details["input"],
               "--new-game", "--engine", "rpg2ke", "--encoding", "windows-1252", "--window", "--no-rtp", "--no-audio", "--no-pause-focus-lost",
               "--no-log-color", "--scaling", "integer"]
    startup = subprocess.STARTUPINFO()
    if background:
        startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow = 4  # SW_SHOWNOACTIVATE
    with (work / "stdout.txt").open("wb") as stdout, (work / "stderr.txt").open("wb") as stderr:
        process = subprocess.Popen(command, cwd=work / "game", env=env, stdin=subprocess.DEVNULL, stdout=stdout,
                                   stderr=stderr, startupinfo=startup)
    return process, dict(details, pid=process.pid)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--architecture", choices=RUNTIMES, default="x64")
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--background", action="store_true")
    parser.add_argument("--prepare", action="store_true")
    args = parser.parse_args()
    if args.prepare:
        print(json.dumps(prepare(args.architecture)), flush=True)
        return 0
    process, details = launch(args.architecture, args.headless, args.background)
    print(json.dumps(details), flush=True)
    return process.wait()


if __name__ == "__main__":
    raise SystemExit(main())
