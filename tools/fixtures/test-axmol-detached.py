"""Exercise a private Axmol window and the native detached WGC texture."""
import argparse
import ctypes as c
import ctypes.wintypes as w
import hashlib
import json
import runpy
import shutil
import subprocess
import tempfile
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TARGETS = ((1, 160, 120), (5, 400, 300), (9, 640, 480))
PALETTE = {0: "#2e4455", 1: "#584463", 5: "#3d635b", 9: "#674e40"}


def test(args, probe, shared, launch, work, evidence):
    scaler = probe["e_executable"](args.scaler_exe)
    reader = probe["e_executable"](args.reader_exe)
    routing_probe = probe["e_executable"](args.routing_probe) if args.routing_probe else None
    evidence["candidate"] = str(scaler)
    foreground = probe["foreground"]()
    cursor = probe["cursor_position"]()
    if not foreground:
        raise RuntimeError("an existing foreground window is required to test background focus preservation")
    candidate = work / "candidate"
    candidate.mkdir()
    exe = shutil.copy2(scaler, candidate / scaler.name)
    shutil.copytree(scaler.parent / "effects", candidate / "effects")
    with Path(exe).open("rb") as file:
        evidence["candidate_sha256"] = hashlib.file_digest(file, "sha256").hexdigest()

    until = shared["until"]
    manifest = work / "axmol.vns"
    source = host = None
    try:
        source, details = launch(args.runtime, background=True)
        evidence["engine"] = details
        window = probe["await_window"](source.pid, lambda view: view["class"] == "GLFW30" and view["visible"]
                                       and view["title"] == details["caption"], 8)
        hwnd = window["hwnd"]
        events = Path(details["events"])
        evidence["ready"] = probe["fixture_ready"](events, "axmol")
        backend = Path(details["backend"]).read_text(encoding="utf-8").splitlines()
        evidence["render_backend"] = backend
        if len(backend) != 2 or ("ANGLE" in backend[0]) != (args.backend == "angle"):
            raise RuntimeError(f"unexpected actual graphics backend: {backend}")
        rect = probe["screen_client"](hwnd)
        evidence["window"] = {**window, "physical_client": rect}
        width, height = rect[2] - rect[0], rect[3] - rect[1]
        if width * 3 != height * 4 or probe["foreground"]() != foreground:
            raise RuntimeError("expected a 4:3 background Axmol window")

        host = subprocess.Popen([exe, "--window", str(hwnd), "--wgc", "--lanczos", "--hidden", "--render-only",
                                 "1600x1080", "--share-texture", str(manifest)], cwd=candidate,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        until(lambda: manifest.is_file() and manifest.stat().st_size > 0, "Axmol shared texture", 15)

        def next_scene(target):
            def capture_match():
                snapshot = shared["frame"](reader, manifest, host.pid)
                expected = shared["expected_color_hash"](snapshot["region"], PALETTE[target])
                evidence["last_texture"] = snapshot
                return snapshot if snapshot["region_rgb_hash"] == expected else None

            return until(capture_match, f"exact scene color for target {target}")

        before = next_scene(0)
        evidence["first_texture"] = before
        evidence["choices"] = []

        def send_at(x, y, messages):
            owner = w.DWORD()
            if (probe["foreground"]() != foreground or source.poll() is not None
                    or not probe["pid_of"](hwnd, c.byref(owner)) or owner.value != source.pid):
                raise RuntimeError("the expected Axmol source or existing foreground window changed")
            client_x, client_y = round(x * width / 800), round(y * height / 600)
            packed = client_x | (client_y << 16)
            for message, state in messages:
                if not probe["post"](hwnd, message, state, packed):
                    raise RuntimeError("could not post to the verified source")
                time.sleep(0.05)

        if args.verify_button_coordinates:
            count = len(probe["input_events"](events, "axmol"))
            send_at(40, 450, ((0x0200, 0),))
            send_at(160, 120, ((0x0201, 1), (0x0202, 0)))
            release = until(lambda: next((item for item in probe["input_events"](events, "axmol")[count:]
                                          if item["event"] == "left-up"), None), "button-only Axmol control")
            observed = probe["input_events"](events, "axmol")[count:]
            evidence["button_coordinate_control"] = {"last_move": [40, 450], "posted_button": [160, 120],
                                                      "observed_release": release, "events": observed}
            if (release["x"], release["y"]) != (40, 450) or any(item["event"] == "target" for item in observed):
                raise RuntimeError("Axmol no longer uses the most recent motion coordinates for a button event")

        for target, x, y in TARGETS:
            count = len(probe["input_events"](events, "axmol"))
            if routing_probe:
                subprocess.run([str(routing_probe), "--axmol-button", str(hwnd), str(source.pid), details["executable"],
                                str(target)], cwd=work, check=True, timeout=5, creationflags=subprocess.CREATE_NO_WINDOW)
            else:
                send_at(x, y, ((0x0200, 0), (0x0201, 1), (0x0202, 0)))
            activation = until(lambda: next((item for item in probe["input_events"](events, "axmol")[count:]
                                             if item["event"] == "target"), None), f"choice {target}")
            if (activation["target"], activation["x"], activation["y"]) != (target, x, y):
                raise RuntimeError(f"unexpected Axmol action: {activation}")
            updated = next_scene(target)
            evidence["choices"].append({"event": activation, "texture": updated})
            if updated["generation"] != before["generation"] or updated["frame_rgb_hash"] == before["frame_rgb_hash"]:
                raise RuntimeError("Axmol actions did not update the stable shared texture")
            before = updated

        visible = [item for item in probe["list_windows"](host.pid) if item["visible"]]
        evidence["desktop"] = {"foreground_preserved": probe["foreground"]() == foreground,
                               "cursor_preserved": probe["cursor_position"]() == cursor, "scaler_windows": visible}
        if not evidence["desktop"]["foreground_preserved"] or not evidence["desktop"]["cursor_preserved"] or visible:
            raise RuntimeError("detached Axmol affected the existing desktop state")

        probe["close_process"](source)
        cleanup = shared["finish_source_close"](host, manifest, probe["close_process"])
        evidence.pop("last_texture")
        evidence.update(status="pass", source_close_cleared_texture=True, source_cleanup=cleanup)
    finally:
        if host is not None:
            probe["close_process"](host)
        if source is not None:
            probe["close_process"](source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler-exe", required=True)
    parser.add_argument("--reader-exe", required=True)
    parser.add_argument("--runtime", required=True)
    parser.add_argument("--backend", choices=("native-gl", "angle"), default="native-gl")
    parser.add_argument("--verify-button-coordinates", action="store_true",
                        help="Check whether a button-only sequence reuses the last motion coordinates.")
    parser.add_argument("--routing-probe", help="Use InputTests.exe to route only preview buttons through the native mapper.")
    args = parser.parse_args()
    probe = runpy.run_path(str(HERE / "test-capture.py"))
    shared = runpy.run_path(str(HERE / "test-suika3-detached.py"))
    fixture = runpy.run_path(str(HERE / "run-axmol.py"))
    probe["set_dpi"](c.c_void_p(-4))
    root = ROOT / "work" / "fixtures"
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="axmol-detached-", dir=root))
    evidence = {"status": "fail", "work": str(work), "engine_version": "Axmol v2.11.5", "requested_backend": args.backend,
                "input_path": "mapped button-only preview" if args.routing_probe else "direct motion and buttons"}
    try:
        test(args, probe, shared, fixture["launch"], work, evidence)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        evidence["failure"] = str(error)
    text = json.dumps(evidence, indent=2)
    (work / "result.json").write_text(text + "\n", encoding="utf-8")
    print(text)
    return int(evidence["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
