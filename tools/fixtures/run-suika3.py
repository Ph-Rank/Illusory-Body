"""Run the original NovelML scene in a verified, portable Suika3 fixture."""
import argparse
import ctypes as c
import ctypes.wintypes as w
import hashlib
import json
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SCENE = HERE / "suika3"
SDK = ROOT / "work" / "suika3-sdk" / "runtime-26.07.13"
EXE = SDK / "suika3-win64.exe"
CONFIG = SDK / "template-config.ini"
FONT = Path(r"C:\Windows\Fonts\segoeui.ttf")
EXE_SHA256 = "9c9b9463f22b63256dd6f32ec9e03f04da7194869e3375bae17cdacfe0ad3cdc"
CONFIG_SHA256 = "567c3e819308f80d6e8b5c61b6857a7475450355c4ee2148a5eae05201641d1c"
CAPTION = "VN Engine Fixture [Suika3]"
PALETTE = {0: "#304d6b", 1: "#5f536f", 5: "#425b52", 9: "#665449"}


def verify(path, expected):
    with path.open("rb") as file:
        if hashlib.file_digest(file, "sha256").hexdigest() != expected:
            raise ValueError(f"unexpected pinned Suika3 file: {path}")


def create_config(work):
    verify(CONFIG, CONFIG_SHA256)
    values = {}
    for line in CONFIG.read_text(encoding="utf-8-sig").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        key, value = line.split("=", 1)
        key, value = key.strip(), value.strip()
        if (key.startswith("game.title.") or re.fullmatch(r"character\.(name|folder)\d+", key)
            or value.endswith(".ogg") or key.endswith((".idle_anime", ".hover_anime"))):
            continue
        if value.endswith(".anime"):
            value = "fixture/still.anime"
        if value.endswith(".png"):
            value = "fixture/transparent.png"
        values[key] = value

    values.update({"game.title": CAPTION, "game.locale": "en", "release_mode.enable": "false",
                   "font.ttf1": "fixture/font.ttf", "msgbox.x": "36", "msgbox.y": "510",
                   "msgbox.image": "fixture/message.png", "sysbtn.idle": "fixture/transparent.png",
                   "sysbtn.hover": "fixture/transparent.png"})
    for index in range(1, 9):
        box = f"choose.box{index}"
        x, y = ((106, 86), (346, 266), (586, 446))[min(index, 3) - 1]
        values.update({f"{box}.x": str(x), f"{box}.y": str(y), f"{box}.margin.top": "14",
                       f"{box}.idle": "fixture/idle.png", f"{box}.hover": "fixture/hover.png"})
    config = "\n".join(f"{key}={value}" for key, value in values.items()) + "\n"
    (work / "config.ini").write_text(config, encoding="utf-8", newline="\n")


def create_assets(work):
    assets = work / "fixture"
    assets.mkdir()
    for file in ("main.ray", "start.novel"):
        (work / file).write_text((SCENE / file).read_text(encoding="utf-8"), encoding="utf-8", newline="\n")
    shutil.copy2(FONT, assets / "font.ttf")
    (assets / "still.anime").write_text(
        "hold {\n    layer: msgbox;\n    start: 0.0;\n    end: 0.01;\n    from-a: 255;\n    to-a: 255;\n}\n",
        encoding="utf-8", newline="\n")
    Image.new("RGBA", (16, 16), (0, 0, 0, 0)).save(assets / "transparent.png")
    Image.new("RGBA", (728, 70), "#294052").save(assets / "message.png")
    for name, fill in (("idle", "#374d66"), ("hover", "#696b6b")):
        button = Image.new("RGBA", (108, 68), fill)
        ImageDraw.Draw(button).rectangle((0, 0, 107, 67), outline="#e3cfa8", width=2)
        button.save(assets / f"{name}.png")

    states = ((0, "opening", "A light is still on at the rail yard."),
              (1, "answer1", "A striped lantern swings in the north window."),
              (5, "answer5", "A track clicks as the air cools."),
              (9, "answer9", "The signal keeper will return at dawn."))
    title_font = ImageFont.truetype(str(FONT), 29)
    body_font = ImageFont.truetype(str(FONT), 22)
    for target, name, line in states:
        frame = Image.new("RGB", (800, 600), PALETTE[target])
        draw = ImageDraw.Draw(frame)
        draw.ellipse((216, 124, 309, 217), fill="#e1c39c")
        draw.polygon([(0, 393), (207, 338), (378, 393), (461, 329), (799, 394), (799, 599), (0, 599)], fill="#263746")
        for offset in (0, 126, 252):
            draw.line((272 + offset, 385, 88 + offset * 2, 514), fill="#aebac0", width=3)
        draw.text((33, 34), "LANTERN YARD", font=title_font, fill="#f9e2bd")
        draw.rectangle((36, 522, 763, 583), fill="#243747", outline="#e9c58f", width=2)
        draw.text((57, 537), line, font=body_font, fill="#ffebcf")
        frame.save(assets / f"{name}.png")


def launch():
    if ROOT.drive.upper() != "E:":
        raise ValueError("the original Suika3 fixture workspace must be on E")
    verify(EXE, EXE_SHA256)
    workspace = ROOT / "work" / "suika3-fixture"
    workspace.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=workspace))
    create_config(work)
    create_assets(work)

    engine = work / EXE.name
    shutil.copy2(EXE, engine)
    temporary = work / "temporary"
    temporary.mkdir()
    env = dict(os.environ, TEMP=str(temporary), TMP=str(temporary))
    with (work / "stdout.txt").open("wb") as stdout, (work / "stderr.txt").open("wb") as stderr:
        process = subprocess.Popen([str(engine)], cwd=work, env=env, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr)
    return process, {"pid": process.pid, "work": str(work), "executable": str(engine), "events": str(work / "save"),
                     "caption": CAPTION, "version": "26.07.13", "sha256": EXE_SHA256}


def graphics_modules(owned_process):
    """Read only the graphics module names in the process returned by launch()."""
    system = c.WinDLL("kernel32", use_last_error=True)
    psapi = c.WinDLL("psapi", use_last_error=True)
    system.OpenProcess.argtypes = (w.DWORD, w.BOOL, w.DWORD)
    system.OpenProcess.restype = w.HANDLE
    system.CloseHandle.argtypes = (w.HANDLE,)
    psapi.EnumProcessModulesEx.argtypes = (w.HANDLE, c.POINTER(w.HMODULE), w.DWORD, c.POINTER(w.DWORD), w.DWORD)
    psapi.EnumProcessModulesEx.restype = w.BOOL
    psapi.GetModuleBaseNameW.argtypes = (w.HANDLE, w.HMODULE, w.LPWSTR, w.DWORD)
    psapi.GetModuleBaseNameW.restype = w.DWORD
    if owned_process.poll() is not None:
        return []
    handle = system.OpenProcess(0x0410, False, owned_process.pid)  # Query information and read this process.
    if not handle:
        return []
    names = {"d3d12.dll", "d3d12core.dll", "d3d11.dll", "d3d9.dll", "dxgi.dll", "opengl32.dll"}
    try:
        modules = (w.HMODULE * 1024)()
        length = w.DWORD()
        if not psapi.EnumProcessModulesEx(handle, modules, c.sizeof(modules), c.byref(length), 3):
            return []
        count = min(length.value // c.sizeof(w.HMODULE), len(modules))
        found = set()
        for module in modules[:count]:
            buffer = c.create_unicode_buffer(260)
            if psapi.GetModuleBaseNameW(handle, module, buffer, len(buffer)) and buffer.value.lower() in names:
                found.add(buffer.value.lower())
        return sorted(found)
    finally:
        system.CloseHandle(handle)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    process, details = launch()
    print(json.dumps(details), flush=True)
    return process.wait()


if __name__ == "__main__":
    raise SystemExit(main())
