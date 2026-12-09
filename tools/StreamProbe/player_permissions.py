"""Check disposable fixture handles from a thread impersonating each running player token."""
import ctypes as C
from ctypes import wintypes as W
import hashlib
from pathlib import Path
import tempfile

import psutil


kernel = C.WinDLL("kernel32", use_last_error=True)
adv = C.WinDLL("advapi32", use_last_error=True)


def api(dll, name, result, *args):
    call = getattr(dll, name)
    call.restype, call.argtypes = result, args
    return call


open_process = api(kernel, "OpenProcess", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
open_token = api(adv, "OpenProcessToken", W.BOOL, W.HANDLE, W.DWORD, C.POINTER(W.HANDLE))
token_info = api(adv, "GetTokenInformation", W.BOOL, W.HANDLE, W.DWORD, W.LPVOID, W.DWORD, C.POINTER(W.DWORD))
duplicate = api(adv, "DuplicateTokenEx", W.BOOL, W.HANDLE, W.DWORD, W.LPVOID, W.DWORD, W.DWORD, C.POINTER(W.HANDLE))
impersonate = api(adv, "SetThreadToken", W.BOOL, W.LPVOID, W.HANDLE)
revert = api(adv, "RevertToSelf", W.BOOL)
close = api(kernel, "CloseHandle", W.BOOL, W.HANDLE)
wait = api(kernel, "WaitForSingleObject", W.DWORD, W.HANDLE, W.DWORD)
create_file = api(kernel, "CreateFileW", W.HANDLE, W.LPCWSTR, W.DWORD, W.DWORD, W.LPVOID, W.DWORD, W.DWORD, W.HANDLE)
volume_path = api(kernel, "GetVolumePathNameW", W.BOOL, W.LPCWSTR, W.LPWSTR, W.DWORD)
volume_info = api(kernel, "GetVolumeInformationW", W.BOOL, W.LPCWSTR, W.LPWSTR, W.DWORD,
                  C.POINTER(W.DWORD), C.POINTER(W.DWORD), C.POINTER(W.DWORD), W.LPWSTR, W.DWORD)
drive_type = api(kernel, "GetDriveTypeW", W.UINT, W.LPCWSTR)


def require(result):
    if not result:
        raise C.WinError(C.get_last_error())


def flag(token, index):
    value, size = W.DWORD(), W.DWORD()
    require(token_info(token, index, C.byref(value), C.sizeof(value), C.byref(size)))
    return bool(value.value)


def describe_volume(folder):
    root = C.create_unicode_buffer(32768)
    require(volume_path(str(folder.resolve()), root, len(root)))
    filesystem = C.create_unicode_buffer(256)
    require(volume_info(root.value, None, 0, None, None, None, filesystem, len(filesystem)))
    return {"filesystem": filesystem.value, "drive_type": drive_type(root.value)}


def access(path, rights, directory=False):
    # OPEN_EXISTING never creates, updates or truncates any tested file.
    handle = create_file(str(path), rights, 7, None, 3, 0x02000000 if directory else 0x80, None)
    if handle == C.c_void_p(-1).value:
        return C.get_last_error()
    close(handle)
    return 0


def probe(root):
    return {name: access(root / "mock-save.dat", mask) for name, mask in
            (("write", 0x40000000), ("append", 4), ("delete", 0x10000), ("attributes", 0x100),
             ("extended_attributes", 0x10), ("set_permissions", 0x40000), ("set_owner", 0x80000))} | {
        name: access(root, mask, directory=True) for name, mask in
        (("create_in_directory", 2), ("create_subdirectory", 4), ("delete_from_directory", 0x40))}


def check_running_token(process, expected_image, dirs, private_control, fixture_pid=None):
    if Path(process.exe()).resolve() != expected_image.resolve():
        raise ValueError("Unexpected test process image")
    proc = open_process(0x1000, False, process.pid)
    require(proc)
    token, copy = W.HANDLE(), W.HANDLE()
    try:
        require(open_token(proc, 0x0a, C.byref(token)))  # TOKEN_QUERY | TOKEN_DUPLICATE
        result = {"pid": process.pid, "image": str(expected_image), "sha256": hashlib.sha256(expected_image.read_bytes()).hexdigest(),
            "app_container": flag(token, 29), "app_silo": flag(token, 48), "ui_access": flag(token, 26)}
        require(duplicate(token, 0x0c, None, 2, 2, C.byref(copy)))
        require(impersonate(None, copy))
        try:
            result["external"] = {name: probe(root) for name, root in dirs.items()}
            result["own_local_state_write"] = access(private_control, 0x40000000)
            if fixture_pid:
                witness = open_process(0x100000, False, fixture_pid)  # SYNCHRONIZE only
                if witness:
                    try:
                        result["fixture_lifetime"] = {"open_error": 0, "wait": wait(witness, 0)}
                    finally:
                        close(witness)
                else:
                    result["fixture_lifetime"] = {"open_error": C.get_last_error()}
        finally:
            require(revert())
        return result
    finally:
        if copy: close(copy)
        if token: close(token)
        close(proc)


def check_permissions(ui_pid, runtime, evidence_dir, local_state, ntfs_lab, fixture=None):
    if fixture and (fixture.ppid() != psutil.Process().pid or Path(fixture.exe()).resolve() !=
                    Path(__file__).resolve().parents[2] / "work/fixtures/bin/VnEngineFixture.exe"):
        raise ValueError("Process lifetime checks require the owned native fixture")
    ui = psutil.Process(ui_pid)
    engine, = [p for p in ui.children() if Path(p.exe()).resolve() == runtime / "VnUpscaler.exe"]
    portable = evidence_dir / "mock-game"
    portable.mkdir()
    with tempfile.TemporaryDirectory(prefix="test-save-", dir=ntfs_lab) as temp, \
            tempfile.NamedTemporaryFile(prefix="vn-permission-", dir=local_state, delete=False) as control:
        personal = Path(temp)
        control.close()  # Allow the tested token to obtain a second handle.
        try:
            data = b"original game settings and save\n"
            dirs = {"workspace": portable, "user_app_data": personal}
            volumes = {name: describe_volume(folder) for name, folder in dirs.items()}
            for folder in dirs.values():
                (folder / "mock-save.dat").write_bytes(data)
            ordinary = {name: probe(folder) for name, folder in dirs.items()}
            processes = [check_running_token(p, image, dirs, Path(control.name), fixture.pid if fixture else None) for p, image in (
                (ui, runtime / "ui/VnUpscaler.WinUI.exe"), (engine, runtime / "VnUpscaler.exe"))]
            files_intact = all((folder / "mock-save.dat").read_bytes() == data and
                               list(folder.iterdir()) == [folder / "mock-save.dat"] for folder in dirs.values())
            expected_formats = all(volume["filesystem"].casefold() == "ntfs" for volume in volumes.values())
            ordinary_access = all(code == 0 for rights in ordinary.values() for code in rights.values())
            restricted_access = all(
                p["app_container"] and p["app_silo"] and not p["ui_access"] and p["own_local_state_write"] == 0 and
                all(code == 5 for rights in p["external"].values() for code in rights.values()) for p in processes)
            passed = expected_formats and files_intact and ordinary_access and restricted_access
            return {"status": "pass" if passed else "failed", "method": "external_thread_impersonating_player_token",
                    "volumes": volumes, "expected_formats": expected_formats, "ordinary_user": ordinary, "player": processes,
                    "fixture_files_intact": files_intact, "error_codes": {"0": "allowed", "5": "access denied"}}
        finally:
            Path(control.name).unlink(missing_ok=True)
