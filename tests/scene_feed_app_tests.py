"""1.13.1: frame generation and DLSS in a game without DLSS (scene_feed/), on this machine's GPU.

scene_app is a game with no upscaler. Each case runs it with the add-on, "Add frame generation" on, and one backend, and
reads the log: the depth and vectors were found, the generator took them, DLSS ran where it can.
  python tests/scene_feed_app_tests.py --app scene_app.exe --addon ....addon64 --reshade ReShade64.dll
      --streamline <folder with NVIDIA's files, DLSS included> --intel <folder with libxess_fg.dll, libxell.dll>
      [--case dx12-dlssg-velocity ...] [--keep folder]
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
ap.add_argument('--addon', type=pathlib.Path)
ap.add_argument('--reshade', type=pathlib.Path)
ap.add_argument('--standalone', type=pathlib.Path, help='instead of --addon and --reshade')
ap.add_argument('--streamline', type=pathlib.Path, required=True)
ap.add_argument('--intel', type=pathlib.Path, required=True)
ap.add_argument('--seconds', type=int, default=14)
ap.add_argument('--case', nargs='*')
ap.add_argument('--keep', type=pathlib.Path)
ap.add_argument('--multiplier', type=int, default=2, help='asked for in the ini, and expected')
ap.add_argument('--ini', default='', help='more lines for MFGAdaUnlock.ini, separated by ;')
a = ap.parse_args()
module = [a.standalone] if a.standalone else [a.addon, a.reshade]
for p in [a.app, a.streamline / 'sl.interposer.dll', a.intel / 'libxess_fg.dll'] + module:
    if p is None or not p.exists():
        print(f'SKIP: {p} not found')
        sys.exit(77)

BACKENDS = {'dlssg': ['[Backend]', 'Selected=DLSSG', '[DLSSG]', 'AddFrameGeneration=1'],
            'xmx': ['[Backend]', 'Selected=DLSSG', '[DLSSG]', 'AddFrameGeneration=1', 'XmxGenerator=1'],
            'xemfg': ['[Backend]', 'Selected=XeMFG', '[XeFG]', f'Multiplier={a.multiplier}', '[DLSSG]', 'AddFrameGeneration=1']}
CASES = [f'dx{api}-{backend}{more}' for api in (12, 11) for backend in BACKENDS for more in ('-velocity', '')]
CASES += [f'dx{api}-{backend}-velocity-resize' for api in (12, 11) for backend in BACKENDS] + ['dx12-off', 'dx11-off']
NL = '\r\n'


def run(case):
    parts = case.split('-')
    api, backend = parts[0][2:], parts[1]
    d = (a.keep / case) if a.keep else pathlib.Path(tempfile.mkdtemp(prefix='mfg-scene-'))
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)
    shutil.copy2(a.app, d / 'scene_app.exe')
    if a.standalone:
        shutil.copy2(a.standalone, d / 'dxgi.dll')
    else:
        shutil.copy2(a.addon, d / 'renodx-mfgunlock.addon64')
        shutil.copy2(a.reshade, d / 'dxgi.dll')
    for f in ('libxess_fg.dll', 'libxell.dll'):
        shutil.copy2(a.intel / f, d / f)
    shutil.copytree(a.streamline, d / "MFGUnlock-Streamline", dirs_exist_ok=True)
    (d / 'ReShade.ini').write_text(NL.join(['[GENERAL]', 'NoDebugInfo=1', '[OVERLAY]', 'TutorialProgress=4', '[RenoDX.MFGUnlock]',
                                                f'ForceMultiplier={0 if a.multiplier == 2 else a.multiplier}', '']))
    ini = [] if backend == 'off' else BACKENDS[backend]
    (d / 'MFGAdaUnlock.ini').write_text(NL.join(ini + a.ini.split(';') + ['']))
    args = [str(d / 'scene_app.exe'), api, str(a.seconds)]
    args += [f'--{x}' for x in ('velocity', 'resize', 'abrupt') if x in parts]
    try:
        # To a file: NVIDIA's nvngx_update.exe outlives the app and would keep a pipe open.
        with open(d / 'out.txt', 'w') as shown_file:
            code = subprocess.run(args, cwd=d, stdout=shown_file, stderr=subprocess.STDOUT, timeout=a.seconds + 45).returncode
        out = (d / 'out.txt').read_text(errors='ignore').strip()
    except subprocess.TimeoutExpired:
        out, code = '(hung)', -1
    log = ''.join(p.read_text(errors='ignore') for p in d.glob('*.log'))
    problems = []
    if code != 0 or 'scene_app: frames' not in out:
        problems.append(f'the app ended with {code}')
    if backend == 'off':
        if 'scene feed' in log.lower():
            problems.append('the feed ran with the option off')
    elif backend == 'xemfg':
        sums = re.findall(r'"native_summary".*?"frames":(\d+),"frames_without_fg":(\d+).*?"blocker":"(\w*)","frames_per_present":(\d+)', log)
        if not sums or int(sums[-1][3]) < a.multiplier or int(sums[-1][1]) * 10 > int(sums[-1][0]):
            problems.append('no generated frames')
        if 'native_scene_frame' not in log:
            problems.append('no frame reached XeMFG')
        print(f'  {case}: (frames, without FG, blocker, frames per present) {sums[-1:]}')
    else:
        # One sample every 5 s while it runs ("slDLSSGGetState reports" logs each number only once).
        shown = [int(n) for n in re.findall(r'presented=(\d+) max=\d+ tagged=', log)]
        states = re.findall(r'status seat=(\S+) state=(\S+) depth=(\d) .*?motion=(\S+)', log)
        dlss = re.findall(r'status dlss=(\S+) quality=(\S+) why=(\S+) (\d+x\d+ -> \d+x\d+)', log)
        print(f'  {case}: presented {shown}, feed {states[-1:]}, DLSS {dlss[-1:]}')
        if not shown or (shown[-1] if 'resize' in parts else min(shown)) < a.multiplier:
            problems.append('no generated frames, or fewer than asked')
        if not states or states[-1][2] != '1':
            problems.append('the depth was not found')
        # The generator's own lists once took the depth away for a frame, a hundred times a run.
        changes = len(re.findall(r'SCENEFEED_LIVE state \S+ -> ', log))
        if changes > 15:
            problems.append(f'the inputs came and went ({changes} state changes)')
        if not dlss or dlss[-1][0] != 'running':
            problems.append('DLSS did not run')
    print(f'{case}: {" | ".join(out.splitlines())[-900:]} -> {"FAIL " + "; ".join(problems) if problems else "ok"}')
    if not a.keep:
        shutil.rmtree(d, ignore_errors=True)
    return not problems


results = [run(c) for c in (a.case or CASES)]
print(f'{sum(results)}/{len(results)} cases passed')
sys.exit(0 if all(results) else 1)
