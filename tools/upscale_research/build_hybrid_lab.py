"""Link the offscreen probe against a completed x64 Release build of Magpie.Core."""

import argparse
from pathlib import Path
import re
import subprocess


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("--core-lib", "--generated", "--link-log", "--out"):
        parser.add_argument(name, type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    log = args.link_log.read_text(encoding="utf-8", errors="replace")
    match = re.search(r"(?m)^\s*.+\\link\.exe (.+) /SUBSYSTEM:WINDOWS", log)
    if match is None:
        raise ValueError("The MSBuild host log needs a full Release link command")
    link = re.findall(r'/LIBPATH:"([^"]+)"|([^\s/"]+\.lib)(?=\s|$)', match[1], flags=re.I)
    lib_dirs = [Path(directory) for directory, _ in link if directory]
    libraries = list(dict.fromkeys(name for _, name in link if name and not re.search(
        r"(?:[\\/:]|^Magpie\.Core\.lib$)", name, re.I)))
    libraries += ["d3dcompiler.lib", "bcrypt.lib", "ucrt.lib"]
    paths = [root / "src/Magpie.Core", root / "src/Magpie.Core/include", root / "src/Shared",
             args.generated.resolve(strict=True)]
    paths.extend((root / "packages").glob("Microsoft.Windows.ImplementationLibrary.*/include"))
    paths.extend(directory.parent / "include" for directory in lib_dirs)
    # Header-only Conan dependencies do not appear in the link command.
    for pattern in ("paral*", "spdlo*"):
        paths.extend((root / "work/conan/p").glob(f"{pattern}/p/include"))
    cmd = ["cl.exe", "/nologo", "/std:c++20", "/utf-8", "/Zc:__cplusplus", "/EHsc", "/O2", "/MT",
           "/DNOMINMAX", "/DWIN32_LEAN_AND_MEAN", "/DWINRT_LEAN_AND_MEAN", "/DWINRT_NO_MODULE_LOCK",
           "/D_UNICODE", "/DUNICODE", "/DMUPARSER_STATIC", "/DSPDLOG_FMT_EXTERNAL", "/DSPDLOG_WCHAR_FILENAMES",
           "/DSPDLOG_NO_EXCEPTIONS", "/D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR",
           *(f"/I{p}" for p in dict.fromkeys(paths) if p.is_dir()),
           str(root / "tools/upscale_research/HybridLab.cpp"), "/Fe:HybridLab.exe", "/link",
           *(f"/LIBPATH:{directory}" for directory in lib_dirs), *libraries,
           str(args.core_lib.resolve(strict=True)), "/NODEFAULTLIB:libucrt.lib"]
    subprocess.run(cmd, cwd=out, check=True)


if __name__ == "__main__":
    main()
