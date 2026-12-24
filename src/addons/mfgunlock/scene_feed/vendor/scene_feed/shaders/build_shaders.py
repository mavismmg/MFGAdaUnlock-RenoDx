"""Build-only FXC driver. No shader source or external shader files are needed at runtime."""
from hashlib import sha256
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


# Symbol, entry point, profile, flags. Match the original D3DCompile invocations,
# including strict IEEE comparisons of invalid motion vectors and depth samples.
STRICT = ("/O3", "/Gis")
PROGRAMS = {
    "compose": [(entry, entry, "cs_5_0", STRICT) for entry in (
        "ComposeCS", "LumaCS", "AuditCS", "FitCS", "SolveCS", "JudgeCS", "DecideCS",
        "GameCameraCS", "CoarseCS", "FlowCS", "StayCS", "LayerVoteCS", "LayerTakeCS", "LayerCostCS", "LayerPickCS",
    )],
    "camera": [("CameraCS", "main", "cs_5_0", ("/O3",))],
    "depth": [
        ("DepthCS", "main", "cs_5_0", ("/O3", "/D", "READ_MS=0")),
        ("DepthMSCS", "main", "cs_5_0", ("/O3", "/D", "READ_MS=1")),
        ("VectorsCS", "main", "cs_5_0", ("/O3", "/D", "VECTORS=1")),
        ("ColorsCS", "main", "cs_5_0", ("/O3", "/D", "COLORS=1")),
    ],
    "layers": [
        ("CompareCS", "Compare", "cs_5_0", ()),
        ("ScreenVS", "ScreenVS", "vs_5_0", ()),
        ("CleanPS", "CleanPS", "ps_5_0", ()),
        ("RestorePS", "RestorePS", "ps_5_0", ()),
    ],
    "seed": [("SeedCS", "Seed", "cs_5_0", ("/WX",))],
    "show": [
        ("ShowVS", "ShowVS", "vs_5_0", ()),
        ("ShowPS", "ShowPS", "ps_5_0", ()),
        ("ShowDecodedPS", "ShowDecodedPS", "ps_5_0", ()),
    ],
    "stretch": [
        ("StretchVS", "StretchVS", "vs_5_0", ("/O3",)),
        ("StretchPS", "StretchPS", "ps_5_0", ("/O3",)),
        ("EncodePS", "EncodePS", "ps_5_0", ("/O3",)),
    ],
    "taa": [("CopyCS", "CopyCS", "cs_5_0", ())],
    "view": [("ViewVS", "ViewVS", "vs_5_0", STRICT), ("ViewPS", "ViewPS", "ps_5_0", STRICT)],
}


def check_dxbc(code: bytes, profile: str) -> None:
    # Check the container and the tokenized shader's stage and model before embedding.
    version = {"ps_5_0": 0x50, "vs_5_0": 0x10050, "cs_5_0": 0x50050}[profile]
    if len(code) < 36 or code[:4] != b"DXBC" or len(code) % 4:
        raise ValueError("Expected an aligned DXBC shader")
    size, count = struct.unpack_from("<II", code, 24)
    if size != len(code) or count > (size - 32) // 4:
        raise ValueError("Invalid DXBC header")
    stages = []
    for offset in struct.unpack_from(f"<{count}I", code, 32):
        if offset < 32 + 4 * count or offset + 8 > size:
            raise ValueError("Invalid DXBC chunk offset")
        kind, length = struct.unpack_from("<4sI", code, offset)
        if offset + 8 + length > size:
            raise ValueError("Truncated DXBC chunk")
        if kind in (b"SHEX", b"SHDR"):
            if length < 8:
                raise ValueError("Truncated bytecode")
            stage, words = struct.unpack_from("<II", code, offset + 8)
            if words * 4 != length:
                raise ValueError("Invalid token count")
            stages.append(stage)
    if stages != [version]:
        raise ValueError(f"Expected {profile}, found {stages}")


def header_entry(symbol: str, code: bytes) -> str:
    lines = ["    " + ", ".join(f"0x{b:02x}" for b in code[i:i + 16]) + ","
             for i in range(0, len(code), 16)]
    return (f"alignas(4) inline constexpr unsigned char {symbol}Bytes[] = {{\n"
            + "\n".join(lines) + "\n};\n"
            + f"inline constexpr D3D12_SHADER_BYTECODE {symbol}{{{symbol}Bytes, sizeof({symbol}Bytes)}};\n")


def build(fxc: Path, out: Path) -> None:
    source = Path(__file__).resolve().parent
    out.mkdir(parents=True, exist_ok=True)
    tools = {tool.name: sha256(tool.read_bytes()).hexdigest()
             for tool in (fxc, fxc.with_name("d3dcompiler_47.dll"))}
    records = {}
    # Never consume a stale .cso or publish a partially generated header set on a compiler error.
    with tempfile.TemporaryDirectory(dir=out) as work:
        stage = Path(work)
        for group, programs in PROGRAMS.items():
            hlsl = source / (group + ".hlsl")
            chunks = ["#pragma once\n#include <d3d12.h>\nnamespace scene_feed::dxbc {\n"]
            for symbol, entry, profile, flags in programs:
                if symbol in records:
                    raise ValueError(f"Duplicate SceneFeed shader {symbol}")
                obj = stage / (symbol + ".cso")
                # Inherit stdout and stderr so all warnings remain visible to the build.
                subprocess.run([fxc, "/nologo", "/T", profile, "/E", entry, *flags, "/Fo", obj, hlsl],
                               check=True, cwd=source)
                code = obj.read_bytes()
                check_dxbc(code, profile)
                chunks.append(header_entry(symbol, code))
                records[symbol] = dict(source=hlsl.name, entry=entry, profile=profile, flags=flags,
                                       bytes=len(code), sha256=sha256(code).hexdigest())
            (stage / (group + ".h")).write_text("".join(chunks) + "}\n", encoding="ascii")
        manifest = dict(tools=tools, programs=records)
        for artifact in stage.iterdir():
            artifact.replace(out / artifact.name)
        (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="ascii")
    print(f"SceneFeed embedded shaders: compiled {len(records)} DXBC programs with {fxc}")


if __name__ == "__main__":
    build(Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).resolve())
