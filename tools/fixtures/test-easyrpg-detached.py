"""Check WGC and real choice changes in the original EasyRPG window."""
import argparse
import ctypes as c
import ctypes.wintypes as w
import hashlib
import json
import re
import runpy
import shutil
import subprocess
import tempfile
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def read_log(path):
    return path.read_text(encoding="utf-8", errors="replace")


def input_bursts(path):
    buttons = []
    previous_frame = -2
    for frame, encoded in re.findall(r"^F (\d+),([^\r\n]+)$", read_log(path), re.MULTILINE):
        actions = encoded.split(",")
        # SDL's physical extended Down can write both mapped RPG actions.
        # A keypad 2 on its own does not establish the expected Down action.
        if set(actions) == {"DOWN", "N2"}:
            name = "DOWN"
        elif "DOWN" in actions or "DECISION" in actions:
            name = encoded
        else:
            continue
        frame = int(frame)
        if not buttons or frame != previous_frame + 1 or buttons[-1] != name:
            buttons.append(name)
        previous_frame = frame
    return buttons


def test(args, probe, shared, fixture, work, evidence):
    scaler = probe["e_executable"](args.scaler_exe)
    reader = probe["e_executable"](args.reader_exe)
    foreground = probe["foreground"]()
    cursor = probe["cursor_position"]()
    if not foreground:
        raise RuntimeError("keep a separate foreground window available for the detached test")
    runtime = work / "candidate"
    runtime.mkdir()
    candidate = Path(shutil.copy2(scaler, runtime / scaler.name))
    shutil.copytree(scaler.parent / "effects", runtime / "effects")
    with candidate.open("rb") as file:
        evidence["scaler_sha256"] = hashlib.file_digest(file, "sha256").hexdigest()
    evidence["candidate"] = str(scaler)

    until = shared["until"]
    manifest = work / "easyrpg.vns"
    engine = app = None
    try:
        engine, prepared = fixture["launch"](args.architecture, background=True)
        evidence["engine"] = prepared
        window = probe["await_window"](engine.pid, lambda item: item["visible"] and item["class"] == "SDL_app"
                                      and item["title"] == prepared["caption"], 8)
        source = window["hwnd"]
        engine_log = Path(prepared["work"]) / "stderr.txt"
        until(lambda: "Loaded Map Map0001.emu" in read_log(engine_log), "original EasyRPG map", 8)
        engine_started = read_log(engine_log)
        backend = re.search(r"SDL2: RendererInfo ([^\r\n]+)", engine_started)
        if "EasyRPG Player 0.8.1.1" not in engine_started or not backend or probe["foreground"]() != foreground:
            raise RuntimeError("the identified EasyRPG SDL2 window must stay in the background")
        evidence["renderer"] = backend.group(1)
        evidence["source"] = {**window, "physical_client": probe["screen_client"](source),
                              "logical_scene": [320, 240], "renderer_log": str(engine_log)}
        app = subprocess.Popen([str(candidate), "--window", str(source), "--wgc", "--lanczos", "--hidden", "--render-only",
                                "1600x1080", "--share-texture", str(manifest)], cwd=runtime,
                               creationflags=subprocess.CREATE_NO_WINDOW)
        until(lambda: manifest.is_file() and manifest.stat().st_size > 0, "EasyRPG shared texture", 13)

        def scene_output(selection):
            def find_color():
                found = shared["frame"](reader, manifest, app.pid)
                evidence["last_texture"] = found
                expected = shared["expected_color_hash"](found["region"], fixture["PALETTE"][selection])
                return found if found["region_rgb_hash"] == expected else None

            return until(find_color, f"original EasyRPG picture {selection}", 8)

        def key(virtual_key):
            owner = w.DWORD()
            if (engine.poll() is not None or probe["foreground"]() != foreground
                    or not probe["pid_of"](source, c.byref(owner)) or owner.value != engine.pid):
                raise RuntimeError("EasyRPG original fixture lost its verified ownership or background position")
            scan = {0x28: 0x150, 0x0d: 0x01c}[virtual_key]
            payload = 1 | (scan << 16)
            if not probe["post"](source, 0x0100, virtual_key, payload):
                raise RuntimeError("could not post key down to exact EasyRPG window")
            time.sleep(0.085)
            if not probe["post"](source, 0x0101, virtual_key, payload | 0xc0000000):
                raise RuntimeError("could not post key up to exact EasyRPG window")
            time.sleep(0.12)

        initial = scene_output(0)
        evidence["first_texture"] = initial
        evidence["choices"] = []
        seen = {initial["frame_rgb_hash"]}
        for choice in (1, 2, 3):
            time.sleep(1.1)
            for _ in range(choice - 1):
                key(0x28)  # VK_DOWN
            key(0x0d)  # VK_RETURN
            image = scene_output(choice)
            evidence["choices"].append({"choice": choice, "texture": image})
            if image["frame_rgb_hash"] in seen or image["generation"] != initial["generation"]:
                raise RuntimeError("selections did not change the same EasyRPG output generation")
            seen.add(image["frame_rgb_hash"])

        visible = [item for item in probe["list_windows"](app.pid) if item["visible"]]
        evidence["desktop"] = {"foreground_preserved": probe["foreground"]() == foreground,
                               "cursor_preserved": probe["cursor_position"]() == cursor, "scaler_windows": visible}
        if not evidence["desktop"]["foreground_preserved"] or not evidence["desktop"]["cursor_preserved"] or visible:
            raise RuntimeError("EasyRPG detached execution affected the existing desktop state")

        probe["close_process"](engine)
        buttons = input_bursts(Path(prepared["input"]))
        evidence["engine_buttons"] = buttons
        if buttons != ["DECISION", "DOWN", "DECISION", "DOWN", "DOWN", "DECISION"]:
            raise RuntimeError("EasyRPG did not record the exact three original choice actions")
        cleanup = shared["finish_source_close"](app, manifest, probe["close_process"])
        evidence.pop("last_texture")
        evidence.update(status="pass", source_close_cleared_texture=True, source_cleanup=cleanup)
    finally:
        if app is not None:
            probe["close_process"](app)
        if engine is not None:
            probe["close_process"](engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler-exe", required=True)
    parser.add_argument("--reader-exe", required=True)
    parser.add_argument("--architecture", choices=("x86", "x64"), default="x64")
    args = parser.parse_args()
    probe = runpy.run_path(str(HERE / "test-capture.py"))
    fixture = runpy.run_path(str(HERE / "run-easyrpg.py"))
    shared = runpy.run_path(str(HERE / "test-suika3-detached.py"))
    probe["set_dpi"](c.c_void_p(-4))
    root = ROOT / "work" / "fixtures"
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"easyrpg-{args.architecture}-detached-", dir=root))
    evidence = {"status": "fail", "work": str(work), "requested_architecture": args.architecture}
    try:
        test(args, probe, shared, fixture, work, evidence)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        evidence["failure"] = str(error)
    result = json.dumps(evidence, indent=2)
    (work / "result.json").write_text(result + "\n", encoding="utf-8")
    print(result)
    return int(evidence["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
