"""1.13.1: Add frame generation in a Vulkan game that creates a D3D12 device first (RDR2 in Vulkan, standalone).

The standalone sees that D3D12 device and starts MFG Unlock's Streamline for D3D12; the Vulkan host then found
Streamline already there and gave up ("the game has its own Streamline; not hosting"): no generated frames.
ngx_sr_vk_app does the same as the game. Every Vulkan run must generate; with ngx_sr_app (--d3d12-app) a D3D12
game must go on generating.

Run by hand: it needs the standalone (the Vulkan layer), built after the add-on it embeds, so it is not in ctest.
  python tests/host_vulkan_after_d3d12_tests.py --app ngx_sr_vk_app.exe --standalone mfgunlock-standalone.dll
      --sl-bin build/sl-samples/sample-v2.14.16/_bin [--d3d12-app ngx_sr_app.exe]
"""
import argparse
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ap = argparse.ArgumentParser()
ap.add_argument('--app', type=pathlib.Path, required=True)
ap.add_argument('--d3d12-app', type=pathlib.Path)
ap.add_argument('--standalone', type=pathlib.Path, required=True)
ap.add_argument('--sl-bin', type=pathlib.Path, required=True)
ap.add_argument('--plugins', type=pathlib.Path,
                help="Streamline's files from here: bin/x64/development of the SDK never loads NVIDIA's downloaded "
                     "plugins, whose file names the 'already started' check does not know")
ap.add_argument('--seconds', type=int, default=10)
ap.add_argument('--only', help='run only the scenario with this name')
ap.add_argument('--ini', action='append', default=[], help='extra [DLSSG] line, e.g. SimulatePreAda=1')
ap.add_argument('--keep', type=pathlib.Path, help='keep the run folders here')
a = ap.parse_args()
for p in (a.app, a.standalone, a.sl_bin / 'sl.interposer.dll', a.sl_bin / 'nvngx_dlss.dll'):
    if not p.exists():
        print(f'SKIP: {p} not found')
        sys.exit(77)

NL = '\r\n'
STREAMLINE = ('sl.interposer.dll', 'sl.common.dll', 'sl.dlss_g.dll', 'sl.reflex.dll', 'sl.pcl.dll', 'nvngx_dlssg.dll')
SCENARIOS = {
    'vulkan only': (a.app, ['--assume-focus']),
    'd3d12 probe, then vulkan': (a.app, ['--d3d12-probe', '--assume-focus']),
    'd3d12 device kept, then vulkan': (a.app, ['--d3d12-keep', '--assume-focus']),
    'd3d12 probe, vulkan probe, then vulkan': (a.app, ['--d3d12-probe', '--vulkan-probe', '--assume-focus']),
}
if a.d3d12_app:
    SCENARIOS['d3d12 game'] = (a.d3d12_app, ['--assume-focus'])
    SCENARIOS['d3d12 game that looks at vulkan'] = (a.d3d12_app, ['--vulkan-probe', '--assume-focus'])


def run(name, app, args, d):
    d.mkdir(parents=True, exist_ok=True)
    shutil.copy2(app, d / app.name)
    shutil.copy2(a.sl_bin / 'nvngx_dlss.dll', d / 'nvngx_dlss.dll')
    shutil.copy2(a.standalone, d / ('winmm.dll' if app == a.app else 'dxgi.dll'))  # what each app imports
    (d / 'MFGUnlock-Streamline').mkdir(exist_ok=True)
    for f in STREAMLINE:
        shutil.copy2((a.plugins or a.sl_bin) / f, d / 'MFGUnlock-Streamline' / f)
    (d / 'MFGUnlock-Core.ini').write_text(NL.join(['[OVERLAY]', 'TutorialProgress=4', '']))
    (d / 'MFGAdaUnlock.ini').write_text(NL.join(['[Backend]', 'Selected=DLSSG', '[DLSSG]', 'AddFrameGeneration=1',
                                                 'XmxGenerator=0', 'StreamlineLog=2', *a.ini,
                                                 '[Diagnostics]', 'CrashDump=1', '']))
    try:
        done = subprocess.run([str(d / app.name), str(a.seconds), *args], cwd=d, capture_output=True, text=True,
                              timeout=a.seconds + 60)
        out, code = done.stdout, done.returncode
    except subprocess.TimeoutExpired as e:
        out, code = (e.stdout or b'').decode(errors='ignore') if isinstance(e.stdout, bytes) else (e.stdout or ''), 'hung'
    if code == 77:
        print(f'SKIP: {out.strip()}')
        sys.exit(77)
    log = (d / 'MFGUnlock-Core.log').read_text(errors='ignore') if (d / 'MFGUnlock-Core.log').exists() else ''
    states = re.findall(r'(?:sl_vulkan "state":|Streamline host: )(.*)', log)
    statuses = re.findall(r'DLSS-G status (0x[0-9a-f]+), frames presented per game frame (\d+)', log + out)
    print(f'--- {name}: exit {code}; {out.strip().splitlines()[-1] if out.strip() else "(no output)"}')
    for s in states:
        print('   ', s.strip()[:230])
    print('    statuses', statuses[-3:])
    problems = []
    if code != 0:
        problems.append(f'the app ended with {code}: {out.strip()[-300:]}')
    if not any(s == '0x0' and int(n) >= 2 for s, n in statuses):
        problems.append('no generated frames')
    for p in problems:
        print(f'    FAIL {p}')
    return not problems


ok = True
for name, (app, args) in SCENARIOS.items():
    if a.only and a.only != name:
        continue
    if a.keep:
        ok &= run(name, app, args, a.keep / re.sub(r'\W+', '-', name))
    else:
        with tempfile.TemporaryDirectory(prefix='mfg-vk-', ignore_cleanup_errors=True) as tmp:
            ok &= run(name, app, args, pathlib.Path(tmp))
print('PASS' if ok else 'FAIL')
sys.exit(0 if ok else 1)
