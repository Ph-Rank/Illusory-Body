"""Generate a MagpieFX effect from the published ArtCNN C4 GLSL weights."""

import argparse
from dataclasses import dataclass
import hashlib
from pathlib import Path
import re


REVISION = "0837e5326e710f49e2ab0a8d995da0708047442e"
MODELS = {
    "ArtCNN_C4F16": (4, "03d0b3d31cb82c898a94a46663021a3e8f02c5a21d69c5cfdf0208de4bfd453e"),
    "ArtCNN_C4F32": (8, "f773bce6cf5fe7e5e5d599a695edd40df5cd7a20c3d08c4d164d07591d5bead3"),
    "ArtCNN_C4F16_DS": (4, "57df650fddec3969e17799f5522c9b03dd2d33b1aeace237fef216bf3858125a"),
}
BIAS = re.compile(r"^\s*V4 result(\d+) = V4\(([^)]+)\);$", re.MULTILINE)
TERM = re.compile(r"^\s*result(\d+) \+= (V4|M4)\(([^)]+)\) \* inp_(\d+)_(\d)_(\d);$", re.MULTILINE)
TILE_SIZE = 8
TILE_AREA = (TILE_SIZE + 2) ** 2


@dataclass(frozen=True)
class Convolution:
    biases: tuple[str, ...]
    terms: tuple[tuple[int, int, int, int, str], ...]


@dataclass(frozen=True)
class Model:
    name: str
    groups: int
    sha256: str
    copyright: str
    layers: tuple[Convolution, ...]


def load_model(source: Path, model_name: str) -> Model:
    groups, checksum = MODELS[model_name]
    data = source.read_bytes()
    actual = hashlib.sha256(data).hexdigest()
    if actual != checksum:
        raise ValueError(f"The pinned {model_name} GLSL SHA-256 is {checksum}, got {actual}")
    header, *blocks = re.split(r"^//!DESC ", data.decode("utf-8"), flags=re.MULTILINE)
    if len(blocks) != 8 or "MIT License" not in header:
        raise ValueError("Unexpected ArtCNN shader layout or missing license notice")
    layers = []
    for index, code in enumerate(blocks[:-1]):
        outputs = 1 if index == 6 else groups
        inputs = 1 if index == 0 else groups
        biases = BIAS.findall(code)
        terms = []
        coordinates = set()
        for key, kind, values, group, x, y in TERM.findall(code):
            if (kind != ("V4" if index == 0 else "M4")
                    or len(values.split(",")) != (4 if index == 0 else 16)):
                raise ValueError("Unexpected weight vector or matrix width")
            coordinate = tuple(map(int, (key, group, x, y)))
            if coordinate in coordinates:
                raise ValueError("Duplicated kernel term")
            coordinates.add(coordinate)
            terms.append((*coordinate, values))
        expected = {(o, i, x, y) for o in range(outputs) for i in range(inputs)
                    for x in range(3) for y in range(3)}
        if (coordinates != expected or [int(k) for k, _ in biases] != list(range(outputs))
                or any(len(values.split(",")) != 4 for _, values in biases)
                or code.count("max(result") != (outputs if 1 <= index <= 4 else 0)):
            raise ValueError(f"Unexpected convolution graph at upstream layer {index}")
        layers.append(Convolution(tuple(values for _, values in biases), tuple(terms)))
    if "Depth-To-Space" not in blocks[-1] or "i0.y * 2 + i0.x" not in blocks[-1]:
        raise ValueError("Unexpected ArtCNN pixel shuffle")
    return Model(model_name, groups, actual, header.strip(), tuple(layers))


def pack_offset(group: int, stride: int) -> str:
    return f"int2({group % stride}, {group // stride})"


def emit_pass(model: Model, index: int) -> str:
    layer = model.layers[index]
    out = ("Skip", "WorkA", "WorkB", "WorkA", "WorkB", "WorkA", "WorkB")[index]
    inputs = "INPUT" if index == 0 else ("WorkA, Skip" if index == 6 else
                                          ("Skip", "WorkA", "WorkB", "WorkA", "WorkB")[index - 1])
    stride = model.groups // 2
    px = f"int2({stride}, 2)"
    pass_name = ("Stem", "Conv and ReLU", "Conv and ReLU", "Conv and ReLU", "Conv and ReLU",
                 "Last feature conv", "Skip and output conv")[index]
    lines = [f"//!PASS {index+1}", f"//!DESC {model.name} · {pass_name}",
             f"//!IN {inputs}", f"//!OUT {out}",
             f"//!BLOCK_SIZE {TILE_SIZE * stride}, {TILE_SIZE * 2}",
             f"//!NUM_THREADS {TILE_SIZE}, {TILE_SIZE}",
             f"void Pass{index+1}(uint2 blockStart, uint3 threadId) {{",
             f"    const int2 origin = int2(blockStart / uint2({stride}, 2));",
             "    const uint lane = threadId.y * 8u + threadId.x;",
             "    for (uint index = lane; index < 100u; index += 64u) {",
             "        const int2 samplePos = origin + int2(index % 10u, index / 10u) - 1;"]
    if index == 0:
        lines.append("        ArtTile[index] = CaptureLuma(INPUT.Load(int3(samplePos, 0)).rgb);")
    else:
        for group in range(model.groups):
            pos = f"int3(samplePos * {px} + {pack_offset(group, stride)}, 0)"
            sample = f"{inputs.split(',')[0]}.Load({pos})"
            if index == 6:
                sample += f" + Skip.Load({pos})"
            lines.append(f"        ArtTile[{TILE_AREA * group}u + index] = {sample};")
    lines += ["    }", "    GroupMemoryBarrierWithGroupSync();",
              "    const uint2 source = uint2(origin) + threadId.xy;",
              "    if (any(source >= GetInputSize())) return;",
              "    const uint center = threadId.y * 10u + threadId.x;"]

    for result, values in enumerate(layer.biases):
        lines.append(f"    MF4 r{result} = MF4({values});")
    loaded = set()
    for dst, group, x, y, values in layer.terms:
        if group not in loaded:
            kind, access = ("MF", ".x") if index == 0 else ("MF4", "")
            for row in range(3):
                for col in range(3):
                    at = TILE_AREA * group + row * (TILE_SIZE + 2) + col
                    lines.append(f"    {kind} tap{group}_{col}_{row} = {kind}(ArtTile[center + {at}u]{access});")
            loaded.add(group)
        tap = f"tap{group}_{x}_{y}"
        text = (f"r{dst} += MF4({values}) * {tap};" if index == 0 else
                f"r{dst} = MulAdd({tap}, MF4x4({values}), r{dst});")
        lines.append(f"    {text}")
    for dst in range(len(layer.biases)):
        loc = ("source" if index == 6 else
               f"source * uint2({stride}, 2) + uint2({dst % stride}, {dst // stride})")
        expr = f"max(r{dst}, MF(0.0))" if 1 <= index <= 4 else f"r{dst}"
        lines.append(f"    {out}[{loc}] = {expr};")
    return "\n".join(lines + ["}", ""])


def render_hlsl(model: Model) -> str:
    metadata = f"""// Generated by tools/upscale_research/convert_artcnn.py.
// Upstream: https://github.com/Artoriuz/ArtCNN/blob/{REVISION}/GLSL/{model.name}.glsl
// Upstream SHA-256: {model.sha256}
{model.copyright}

//!MAGPIE EFFECT
//!VERSION 4
//!USE MulAdd
//!CAPABILITY FP16

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH * 2
//!HEIGHT INPUT_HEIGHT * 2
Texture2D OUTPUT;

//!SAMPLER
//!FILTER LINEAR
SamplerState ChromaSampler;

"""
    for texture in ("Skip", "WorkA", "WorkB"):
        metadata += f"""//!TEXTURE
//!WIDTH INPUT_WIDTH * {model.groups // 2}
//!HEIGHT INPUT_HEIGHT * 2
//!FORMAT R16G16B16A16_FLOAT
Texture2D {texture};

"""
    metadata += f"""//!COMMON
groupshared float4 ArtTile[{TILE_AREA * model.groups}];

float CaptureLuma(float3 rgb) {{
    return dot(rgb, float3(0.2126, 0.7152, 0.0722));
}}

"""
    resolve = f"""//!PASS 8
//!DESC {model.name} · 2x luma and original chroma
//!IN INPUT, WorkB
//!OUT OUTPUT
//!BLOCK_SIZE 16, 16
//!NUM_THREADS 8, 8
void Pass8(uint2 blockStart, uint3 threadId) {{
    const uint2 source = blockStart / 2u + threadId.xy;
    if (any(source >= GetInputSize())) return;
    const float4 luma = WorkB.Load(int3(source, 0));
    [unroll]
    for (uint y = 0; y < 2; ++y) {{
        [unroll]
        for (uint x = 0; x < 2; ++x) {{
            const uint2 target = source * 2u + uint2(x, y);
            const float2 uv = (float2(target) + 0.5) * GetOutputPt();
            const float3 original = INPUT.SampleLevel(ChromaSampler, uv, 0).rgb;
            const float accent = saturate(luma[y * 2u + x]) - CaptureLuma(original);
            OUTPUT[target] = float4(saturate(original + accent), 1.0);
        }}
    }}
}}
"""
    return metadata + "\n".join(emit_pass(model, i) for i in range(7)) + "\n" + resolve


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", choices=MODELS, required=True)
    parser.add_argument("--glsl", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    try:
        effect = render_hlsl(load_model(args.glsl, args.model))
        if args.check:
            if args.out.read_text(encoding="utf-8") != effect:
                raise ValueError("Generated source differs from the checkpoint")
        else:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(effect, encoding="utf-8", newline="\n")
        print(args.out)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
