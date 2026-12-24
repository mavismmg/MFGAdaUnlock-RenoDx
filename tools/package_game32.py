# SPDX-License-Identifier: MIT
"""The download for 32-bit games: python tools/package_game32.py <version> [output folder]

Takes what tests/game32/build.py and the standalone's build made (it builds nothing) and writes
mfgunlock-32bit.zip: vulkan-1.dll for the game's folder, the 64-bit helper's folder, a short guide and the licenses.
DXVK and NVIDIA's files are not in it: the guide says where they come from.
"""
import pathlib
import re
import struct
import sys
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
GUIDE = """MFG Unlock {version} for 32-bit games (experimental)

For 32-bit DirectX 9 and DirectX 11 games, run on DXVK. Not for games with anti-cheat.
Full guide: https://github.com/mavismmg/MFGAdaUnlock-RenoDx/blob/main/docs/32-bit-games.md

1. DXVK: download it from https://github.com/doitsujin/dxvk/releases and copy from its x32 folder, beside the game's exe:
     DirectX 9 game:   d3d9.dll
     DirectX 11 game:  d3d11.dll and dxgi.dll
2. Copy vulkan-1.dll and the folder MFGUnlock-Helper64 from this zip to the same place.
3. Open MFGUnlock-Helper64\\MFGUnlockHelper64.exe once. It downloads NVIDIA's Streamline files from NVIDIA's own release.
4. Start the game. Ctrl+Home opens the panel.

To remove it: delete vulkan-1.dll, MFGUnlock-Helper64, MFGUnlock32.log and DXVK's files.
If something fails, send MFGUnlock32.log and MFGUnlock-Helper64\\MFGUnlock-Core.log.
"""


def machine(path: pathlib.Path) -> int:
    data = path.read_bytes()
    return struct.unpack_from("<H", data, struct.unpack_from("<I", data, 0x3C)[0] + 4)[0]


def main() -> int:
    if len(sys.argv) < 2 or not re.fullmatch(r"\d+\.\d+\.\d+", sys.argv[1]):
        sys.exit(__doc__)
    version = sys.argv[1]
    out = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "build"
    cache = (ROOT / "build/native/CMakeCache.txt").read_text(errors="ignore")
    renodx = pathlib.Path(re.search(r"RENODX_SOURCE_DIR:\w+=(.*)", cache).group(1).strip())
    files = {  # name in the zip: (source, machine)
        "vulkan-1.dll": (ROOT / "build/game32/MFGUnlock32.dll", 0x14C),
        "MFGUnlock-Helper64/MFGUnlockHelper64.exe": (ROOT / "build/game32/MFGUnlockHelper64.exe", 0x8664),
        "MFGUnlock-Helper64/winmm.dll": (ROOT / "build/standalone/Release/mfgunlock-standalone.dll", 0x8664),
    }
    licenses = [("MFG Unlock (MIT)", ROOT / "LICENSE"), ("ReShade (BSD-3-Clause)", ROOT / "build/reshade-src/LICENSE.md"),
                ("MinHook (BSD-2-Clause)", renodx / "external/reshade/deps/minhook/LICENSE.txt")]
    licenses += [("MFG-Unlocker, by dashdogy (MIT)", p) for p in sorted((ROOT / "src/addons/mfgunlock/scene_feed").rglob("LICENSE*"))[:1]]
    for path in [f[0] for f in files.values()] + [l[1] for l in licenses]:
        if not path.exists():
            sys.exit(f"package_game32: {path} is missing")
    for name, (path, expected) in files.items():
        if machine(path) != expected:
            sys.exit(f"package_game32: {name} is for another processor")
    out.mkdir(parents=True, exist_ok=True)
    target = out / "mfgunlock-32bit.zip"
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, (path, _) in files.items():
            z.write(path, name)
        z.writestr("README.txt", GUIDE.format(version=version).replace("\n", "\r\n"))
        z.writestr("LICENSES.txt", "\r\n\r\n".join(f"==== {title}\r\n\r\n" + path.read_text(encoding="utf-8-sig").replace("\r\n", "\n").replace("\n", "\r\n")
                                                   for title, path in licenses))
    print(f"{target} ({target.stat().st_size // 1024} KiB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
