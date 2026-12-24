"""2.0.0: frame generation and DLSS in a game without DLSS (scene_feed/), on this machine's GPU.

scene_app is a game with no upscaler. Each case runs it with the add-on, "Add frame generation" on, and one backend, and
reads the log: the depth and vectors were found, the generator took them, DLSS ran where it can.
  python tests/scene_feed_app_tests.py --app scene_app.exe --addon ....addon64 --reshade ReShade64.dll
      --streamline <folder with NVIDIA's files, DLSS included> --intel <folder with libxess_fg.dll, libxell.dll>
      [--case dx12-dlssg-velocity ...] [--keep folder]
"""
import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ap = argparse.ArgumentParser()
ap.add_argument('--app', type=pathlib.Path, required=True)
ap.add_argument('--vk-app', type=pathlib.Path, help='scene_vk_app.exe, for the vk-... cases (with --standalone)')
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
ap.add_argument('--game-dlss', type=pathlib.Path, help='the nvngx_dlss.dll beside the app in dlss11 and ngx11 cases')
ap.add_argument('--updater', action='store_true', help="leave NVIDIA's updater on, as in a real game")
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
CASES += [f'dx11-{backend}-{more}' for backend in BACKENDS for more in ('dlss11', 'dlss11-low-late', 'dlss11-low-wide', 'ngx11')] if a.updater else []
CASES += [f'dx{api}-{backend}-velocity-resize' for api in (12, 11) for backend in BACKENDS] + ['dx12-off', 'dx11-off', 'dx12-dlssg-velocity-mod', 'dx11-dlssg-velocity-mod', 'dx12-dlssg-host-mod'] + [f'dx12-{b}-{u}' for b in BACKENDS for u in ('fsr2', 'fsr1')]
if a.vk_app:  # by hand, as host_vulkan_after_d3d12_tests.py: the Vulkan layer is the standalone's
    CASES = [f'vk-{backend}{more}' for backend in BACKENDS for more in ('-velocity', '', '-velocity-resize')] + ['vk-off']
NL = '\r\n'


# NVIDIA's updater: 16 processes a run, which wait for 15 minutes. A matrix of runs piles up hundreds of them.
# Without it NGX has no DLSS for a game that asks itself, so dlss11 and ngx11 cases need --updater.
ENV = dict(os.environ) if a.updater else dict(os.environ, __NGX_DISABLE_UPDATER='1')


def run(case):
    parts = case.split('-')
    api, backend = parts[0][2:], parts[1]
    vulkan = parts[0] == 'vk'
    name = 'scene_vk_app' if vulkan else 'scene_app'
    d = (a.keep / case) if a.keep else pathlib.Path(tempfile.mkdtemp(prefix='mfg-scene-'))
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True, exist_ok=True)
    shutil.copy2(a.vk_app if vulkan else a.app, d / f'{name}.exe')
    if a.standalone:
        shutil.copy2(a.standalone, d / ('winmm.dll' if vulkan else 'dxgi.dll'))
    else:
        shutil.copy2(a.addon, d / 'renodx-mfgunlock.addon64')
        shutil.copy2(a.reshade, d / 'dxgi.dll')
    for f in ('libxess_fg.dll', 'libxell.dll'):
        shutil.copy2(a.intel / f, d / f)
    shutil.copytree(a.streamline, d / "MFGUnlock-Streamline", dirs_exist_ok=True)
    # The standalone keeps its settings in a file of its own.
    (d / ('MFGUnlock-Core.ini' if a.standalone else 'ReShade.ini')).write_text(NL.join(['[GENERAL]', 'NoDebugInfo=1', '[OVERLAY]', 'TutorialProgress=4', '[RenoDX.MFGUnlock]',
                                                f'ForceMultiplier={0 if a.multiplier == 2 else a.multiplier}', '']))
    ini = [] if backend == 'off' else BACKENDS[backend]
    (d / 'MFGAdaUnlock.ini').write_text(NL.join(ini + a.ini.split(';') + ['']))
    args = [str(d / f'{name}.exe')] + ([] if vulkan else [api]) + [str(a.seconds)]
    args += [f'--{x}' for x in ('velocity', 'still', 'resize', 'abrupt', 'dlss11', 'low', 'late', 'old', 'wide', 'mod', 'ngx11', 'fsr2', 'fsr1') if x in parts]
    if 'dlss11' in parts or 'ngx11' in parts or 'host' in parts:  # as the game ships it
        shutil.copy2(a.game_dlss or a.streamline / 'nvngx_dlss.dll', d / 'nvngx_dlss.dll')
    if 'mod' in parts:
        shutil.copy2(a.app.parent / 'stuck_mod.dll', d / 'stuck_mod.dll')
    try:
        # To a file: NVIDIA's nvngx_update.exe outlives the app and would keep a pipe open.
        with open(d / 'out.txt', 'w') as shown_file:
            code = subprocess.run(args, cwd=d, env=ENV, stdout=shown_file, stderr=subprocess.STDOUT, timeout=a.seconds + 45).returncode
        out = (d / 'out.txt').read_text(errors='ignore').strip()
    except subprocess.TimeoutExpired:
        out, code = '(hung)', -1
    seen = re.search(r'screen looks (\d+), black (\d+), frozen (\d+)', out)
    log = ''.join(p.read_text(errors='ignore') for p in d.glob('*.log'))
    problems = []
    if code != 0 or f'{name}: frames' not in out:
        problems.append(f'the app ended with {code}')
    if seen and int(seen[1]) and (int(seen[2]) * 4 > int(seen[1]) or int(seen[3]) * 4 > int(seen[1])):
        problems.append('the screen was black or stood still')
    if 'fsr2' in parts and not ('takes 853x480 to 1280x720' in log and 'names: ' in log and 'rw_upscaled_output' in log):
        problems.append("the app's own upscaler was not written down")
    if 'host' in parts:  # a game with DLSS it never uses (sl_host.hpp): nothing to generate from, but it has to run
        if "the game's swap chain is Streamline's" not in log:
            problems.append('Streamline did not make the swap chain')
    elif backend == 'off':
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
        if 'resize' in parts:  # the samples can all fall on the moment after a resize: what it settled on counts too
            shown += [int(n) for n in re.findall(r'slDLSSGGetState reports (\d+) frame', log)[-1:]]
        states = re.findall(r'status seat=(\S+) state=(\S+) depth=(\d) .*?motion=(\S+)', log)
        dlss = re.findall(r'status dlss=(\S+) quality=(\S+) why=(\S+) (\d+x\d+ -> \d+x\d+)', log)
        print(f'  {case}: presented {shown}, feed {states[-1:]}, DLSS {dlss[-1:]}')
        # Each sample is one frame: with three runs at a time a hitch of under 0.1 s can fall on it, while ReShade's own
        # count stays at twice the game's. A generator that stopped shows in every sample.
        if not shown or max(shown) < a.multiplier:
            problems.append('no generated frames, or fewer than asked')
        if not states or states[-1][2] != '1':
            problems.append('the depth was not found')
        # The generator's own lists once took the depth away for a frame, a hundred times a run.
        changes = len(re.findall(r'SCENEFEED_LIVE state \S+ -> ', log))
        if changes > 15:
            problems.append(f'the inputs came and went ({changes} state changes)')
        if 'dlss11' in parts:  # the game's own DLSS keeps running; what it is given feeds the generator
            if "the game's dlss call feeds the generator" not in log:
                problems.append("the game's own DLSS call was not read")
        elif 'fsr2' in parts:  # an upscaler with no DLL: DLSS runs in its place, from its passes
            if "DLSS took the place of the game's fsr2 upscaler: 853x480 -> 1280x720" not in log:
                problems.append("DLSS did not take the place of the app's own upscaler")
            replaced = [int(n) for n in re.findall(r'status game_inputs .*?replaced=(\d+)', log)]
            if not replaced or replaced[-1] < 60:
                problems.append(f'DLSS took its place only on {replaced[-1:]} frames')
        elif 'fsr1' in parts:  # enlarged from the finished picture alone: DLSS has no place there and says so
            if not dlss or dlss[-1][0] != 'unsupported' or dlss[-1][2] != 'depth_size':
                problems.append('DLSS did not stay off for the size of the depth')
        elif not dlss or dlss[-1][0] != 'running':
            problems.append('DLSS did not run')
    print(f'{case}: {" | ".join(out.splitlines())[-900:]} -> {"FAIL " + "; ".join(problems) if problems else "ok"}')
    if not a.keep:
        shutil.rmtree(d, ignore_errors=True)
    return not problems


results = [run(c) for c in (a.case or CASES)]
print(f'{sum(results)}/{len(results)} cases passed')
sys.exit(0 if all(results) else 1)
