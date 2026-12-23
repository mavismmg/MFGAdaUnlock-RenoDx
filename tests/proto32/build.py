# Builds both halves: python build.py   (Visual Studio 2022, into build/proto32)
import pathlib, subprocess
here = pathlib.Path(__file__).resolve().parent; root = here.parents[1]; out = root / "build/proto32"; out.mkdir(parents=True, exist_ok=True)
vc = r'"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"'
flags = "/nologo /std:c++20 /O2 /EHsc /MT /W3 /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN"
sl = root.parent / "renodx-build/external/Streamline/include"; vk = root / "build/deps/vulkan-headers/include"
jobs = [("x86", "game32.cpp", vk, "user32.lib gdi32.lib winmm.lib"), ("x64", "helper64.cpp", sl, "user32.lib d3d12.lib dxgi.lib"),
        ("x64", "watch64.cpp", sl, "user32.lib d3d11.lib dxgi.lib")]
run = []
for arch, source, include, libs in jobs:
    name = source[:-4]; bat = out / f"{name}.bat"
    bat.write_text(f'@call {vc} {arch} >nul\n@cl {flags} /I"{include}" "{here / source}" /Fo"{out / name}.obj" /Fe"{out / name}.exe" /link {libs}\n')
    run.append(subprocess.Popen(["cmd", "/c", str(bat)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace"))
bad = 0
for p in run: print(p.communicate()[0][-3500:]); bad |= p.returncode
raise SystemExit(bad)
