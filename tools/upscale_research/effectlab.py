"""Run a standalone effect through the existing single-stage EffectLab preset."""

import hashlib
import json
from pathlib import Path
import shutil
import subprocess


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def stage_effect(work: Path, shader: Path, effects_root: Path,
                 companions: tuple[Path, ...] = ()) -> dict:
    effects = work / "effects"
    effects.mkdir(parents=True)
    (work / ".vn-effect-lab").touch()
    # EffectLab's existing `bilinear` route draws one effect from this path.
    # Each candidate has its own scratch directory and compiler cache.
    alias = effects / "Bilinear.hlsl"
    shutil.copyfile(shader, alias)
    stub = effects_root / "StubDefs.hlsli"
    shutil.copyfile(stub, effects / stub.name)
    shutil.copyfile(stub, work / stub.name)
    for source in companions:
        shutil.copyfile(source, effects / source.name)
    return {"shader": str(shader), "shader_sha256": sha256(alias),
            "companions": {path.name: sha256(path) for path in companions}}


def render(runner: Path, scratch: Path, source: Path, output: Path, size: tuple[int, int],
           precision: str, samples: int = 0) -> dict:
    args = [str(runner), str(scratch), "bilinear", str(source), str(output),
            *(str(v) for v in size), str(samples), precision]
    run = subprocess.run(args, capture_output=True, timeout=55, check=False,
                         text=True, encoding="utf-8", errors="replace")
    if run.returncode or not output.is_file():
        raise RuntimeError(f"EffectLab failed on {output.name} in {scratch.name}: {run.stderr.strip()}")
    return json.loads(run.stdout)
