# SPDX-License-Identifier: MIT
# Runs dx9_app with DXVK and MFG Unlock in a folder of its own: python tests/game32/run.py <name> <dlssg|xmx|xemfg|off> [app options]
import os, pathlib, re, shutil, subprocess, sys
root = pathlib.Path(__file__).resolve().parents[2]; b = root / "build"; name, backend, *options = sys.argv[1:]
extra = options.pop(options.index("--ini") + 1) if "--ini" in options else ""   # more lines, separated by ;
options = [o for o in options if o != "--ini"]
dx11 = "--dx11" in options; options = [o for o in options if o != "--dx11"]   # scene_app32 in DirectX 11, MFG Unlock as vulkan-1.dll: as a real game
INI = {"dlssg": "[Backend]\nSelected=DLSSG\n[DLSSG]\nAddFrameGeneration=1\n", "xmx": "[Backend]\nSelected=DLSSG\n[DLSSG]\nAddFrameGeneration=1\nXmxGenerator=1\n",
       "xemfg": "[Backend]\nSelected=XeMFG\n[XeFG]\nMultiplier=2\n[DLSSG]\nAddFrameGeneration=1\n"}
d = b / "game32/runs" / name; shutil.rmtree(d, ignore_errors=True); h = d / "MFGUnlock-Helper64"; h.mkdir(parents=True)
app = "scene_app32.exe" if dx11 else "dx9_app.exe"; shutil.copy2(b / "game32" / app, d)
for f in ("d3d11.dll", "dxgi.dll") if dx11 else ("d3d9.dll",): shutil.copy2(b / "deps/dxvk/dxvk-3.2.1/x32" / f, d)
if not dx11 or backend != "off": shutil.copy2(b / "game32/MFGUnlock32.dll", d / ("vulkan-1.dll" if dx11 else "MFGUnlock32.dll"))
if backend != "off":
    shutil.copy2(b / "game32/MFGUnlockHelper64.exe", h); shutil.copy2(b / "standalone/Release/mfgunlock-standalone.dll", h / "winmm.dll")
    shutil.copytree(b / "scene-feed-rt/sl", h / "MFGUnlock-Streamline")
    for f in ("libxess_fg.dll", "libxell.dll"): shutil.copy2(b / "scene-feed-rt/fail-resize" / f, h)
    (h / "MFGAdaUnlock.ini").write_text(INI[backend] + "[Diagnostics]\nCrashDump=1\n" + extra.replace(";", "\n") + "\n"); (h / "MFGUnlock-Core.ini").write_text("[GENERAL]\nNoDebugInfo=1\n[OVERLAY]\nTutorialProgress=4\n[RenoDX.MFGUnlock]\nForceMultiplier=0\n")
elif not dx11: options.append("--off")
seconds = float(options[options.index("--seconds") + 1]) if "--seconds" in options else 15
if dx11: options = ["11", str(seconds)] + [o for i, o in enumerate(options) if o != "--seconds" and (i == 0 or options[i - 1] != "--seconds")]
with open(d / "out.txt", "w") as out:
    try: code = subprocess.run([str(d / app), *options], cwd=d, stdout=out, stderr=subprocess.STDOUT, timeout=seconds + 45, env=dict(os.environ, __NGX_DISABLE_UPDATER="1", DXVK_LOG_PATH=str(d))).returncode
    except subprocess.TimeoutExpired: code = "hung"
print(name, "exit", code); print((d / "out.txt").read_text(errors="ignore")[-1500:])
log = d / "MFGUnlock32.log"
if log.exists(): print("--- game side\n" + log.read_text(encoding="utf-8-sig", errors="ignore")[-3500:])
text = "".join(p.read_text(errors="ignore") for p in h.glob("*.log")); print("--- helper: log", len(text), "bytes; presented", re.findall(r"presented=(\d+) max=\d+ tagged=", text), "; states", re.findall(r"status seat=(\S+) state=(\S+) depth=(\d) .*?motion=(\S+)", text)[-2:])
print("\n".join(l[-260:] for l in text.splitlines() if re.search(r"SCENEFEED_LIVE bridge|ERROR| failed", l))[-3500:])
