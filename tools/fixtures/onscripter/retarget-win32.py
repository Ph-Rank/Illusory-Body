"""Prepare the pinned ONScripter bundle for a Windows x86 fixture build."""
import copy
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


MSBUILD = "http://schemas.microsoft.com/developer/msbuild/2003"
ET.register_namespace("", MSBUILD)


def retarget_project(project, source, target):
    tree = ET.parse(project, parser=ET.XMLParser(target=ET.TreeBuilder(insert_comments=True)))
    root = tree.getroot()
    for element in list(root):
        condition = element.get("Condition", "")
        if f"'{source}'" not in condition:
            continue
        clone = copy.deepcopy(element)
        target_condition = condition.replace(f"'{source}'", f"'{target}'")
        clone.set("Condition", target_condition)
        for child in clone.iter():
            if child.text:
                child.text = child.text.replace("MachineX64", "MachineX86")
                if project.name == "ONScripter.vcxproj" and child.tag == f"{{{MSBUILD}}}LibraryPath":
                    child.text = child.text.replace("$(LibraryPath)", "..\\Release;$(LibraryPath)")
        peers = [existing for existing in root if existing.tag == element.tag
                 and existing.get("Label") == element.get("Label")
                 and existing.get("Condition") == target_condition]
        for peer in peers:
            root.remove(peer)
        root.insert(list(root).index(element) + 1, clone)
    tree.write(project, encoding="utf-8", xml_declaration=True)


def retarget_solution(solution, root):
    contents = solution.read_text(encoding="utf-8-sig")
    configs = {"x86": {}, "x64": {}}
    for guid, platform, config in re.findall(r"(\{[^}]+\})\.Release\|(x86|x64)\.ActiveCfg\s*=\s*([^\n]+)", contents):
        configs[platform][guid] = config.strip()
    entries = r'^Project\("[^\"]+"\)\s*=\s*"([^\"]+)",\s*"([^\"]+\.vcxproj)",\s*"([^\"]+)"'
    for name, path, guid in re.findall(entries, contents, flags=re.MULTILINE):
        source = configs["x64"].get(guid)
        target = configs["x86"].get(guid)
        if source and target and source != target:
            project = (solution.parent / path).resolve(strict=True)
            if not project.is_relative_to(root):
                raise RuntimeError("the pinned solution references a project outside its checkout")
            retarget_project(project, source, target)
            print(name, source, target)


def correct_windows_header_packing(root):
    header = root / "SDL-1.2.15" / "include" / "SDL_syswm.h"
    contents = header.read_bytes()
    old = b"#define WIN32_LEAN_AND_MEAN\n#include <windows.h>\n"
    new = (b"#define WIN32_LEAN_AND_MEAN\n"
           b"#if defined(_MSC_VER) && defined(_M_IX86)\n"
           b"/* Windows API types keep SDK packing inside SDL's 4-byte layout. */\n"
           b"#pragma pack(push, 8)\n"
           b"#endif\n"
           b"#include <windows.h>\n"
           b"#if defined(_MSC_VER) && defined(_M_IX86)\n"
           b"#pragma pack(pop)\n"
           b"#endif\n")
    if b"\r\n" in contents:
        old, new = (text.replace(b"\n", b"\r\n") for text in (old, new))
    if contents.count(old) != 1:
        raise RuntimeError("unexpected pinned SDL system window header")
    header.write_bytes(contents.replace(old, new))


def main():
    root = Path(sys.argv[1]).resolve(strict=True)
    if root.drive.upper() != "E:" or not root.name.startswith("ogapee-x86-20230825-"):
        raise ValueError("the retarget requires its isolated Win32 checkout on E")
    retarget_solution(root / "ONScripter_win.sln", root)
    retarget_solution(root / "onscripter-20230825" / "ONScripter.sln", root)
    correct_windows_header_packing(root)


if __name__ == "__main__":
    main()
