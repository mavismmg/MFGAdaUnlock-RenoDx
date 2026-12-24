# SPDX-License-Identifier: MIT
# The parts of the 32-bit games' support the CMake builds do not make: MFGUnlock32.dll, the helper's exe, the test game.
#   python tests/game32/build.py      into build/game32 (Visual Studio 2022). The 64-bit mod is built as always.
import concurrent.futures, os, pathlib, re, subprocess, sys
root = pathlib.Path(__file__).resolve().parents[2]; feed = root / "src/addons/mfgunlock/scene_feed"; out = root / "build/game32"; out.mkdir(parents=True, exist_ok=True)
cache = (root / "build/native/CMakeCache.txt").read_text(errors="ignore"); get = lambda key: re.search(key + r":\w+=(.*)", cache).group(1).strip()
vc = r'"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"'
hook = pathlib.Path(get("RENODX_SOURCE_DIR")) / "external/reshade/deps/minhook"   # with its 32-bit half
native = root / "build/native/xemfg"; sl = pathlib.Path(get("RENODX_SOURCE_DIR")) / "external/Streamline"
common = "/nologo /c /O2 /MT /W3 /EHsc /utf-8 /bigobj /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN"
includes = [feed / "shim", feed / "vendor", feed, native / "scene_feed/generated", native / "xvk", get("XEMFG_VULKAN_HEADERS"), hook / "include", sl / "include", sl / "external/ngx-sdk/include"]
mod = f'{common} /std:c++20 /wd4244 /wd4267 /wd4018 "/FI{feed / "shim/rename.h"}" ' + " ".join(f'/I"{i}"' for i in includes)
vendor = [f"vendor/scene_feed/{n}.cpp" for n in ("vulkan_front", "vulkan_input_ring", "vulkan_observer", "bridge_back")]
dll = [(feed / s, mod) for s in vendor + ["feed_vulkan.cpp", "shim_minhook.cpp", "game32/chain32.cpp", "game32/input32.cpp", "game32/live32.cpp", "game32/dll32.cpp"]]
dll += [(hook / "src" / s, f'{common} /I"{hook / "include"}"') for s in ("buffer.c", "hook.c", "trampoline.c", "hde/hde32.c")]
targets = [("x86", "MFGUnlock32.dll", dll, "/DLL user32.lib"), ("x64", "MFGUnlockHelper64.exe", [(feed / "game32/helper64.cpp", common + " /std:c++20")], "/SUBSYSTEM:WINDOWS user32.lib dxgi.lib winmm.lib"),
           ("x86", "dx9_app.exe", [(root / "tests/game32/dx9_app.cpp", common + " /std:c++20")], "user32.lib"),
           ("x86", "scene_app32.exe", [(root / "tests/scene_app.cpp", f'{common} /std:c++20 /I"{sl / "external/ngx-sdk/include"}"')], "d3d11.lib d3d12.lib dxgi.lib dxguid.lib d3dcompiler.lib user32.lib advapi32.lib gdi32.lib")]
def run(name, arch, line):
    bat = out / f"{name}.bat"; bat.write_text(f"@call {vc} {arch} >nul 2>&1\n@{line}\n")
    done = subprocess.run(["cmd", "/c", str(bat)], capture_output=True, text=True, errors="replace"); return done.returncode, done.stdout
jobs = [(f"{t[1]}-{s.stem}", t[0], f'cl {f} "{s}" /Fo"{out / (t[1] + "-" + s.stem)}.obj"') for t in targets for s, f in t[2]]
bad = 0
with concurrent.futures.ThreadPoolExecutor(5) as pool:
    for code, text in pool.map(lambda j: run(*j), jobs):
        if code or re.search(r"(warning|error) C", text): print(text[-3000:])
        bad |= code
if not bad:
    for arch, name, sources, libs in targets:
        objects = " ".join(f'"{out / (name + "-" + s.stem)}.obj"' for s, _ in sources)
        code, text = run(name + "-link", arch, f'link /nologo {objects} /OUT:"{out / name}" {libs}'); bad |= code
        if code: print(text[-3000:])
print("built" if not bad else "FAILED"); sys.exit(bad)
