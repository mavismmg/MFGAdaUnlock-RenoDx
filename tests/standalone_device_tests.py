"""1.13.1: the standalone's D3D12 device refuses the interfaces its core does not wrap.

ReShade 6.7.3 wraps up to ID3D12Device14 and passed a query for ID3D12Device15 on to the original device. The
caller then used descriptor handles in ReShade's encoding on it, and the driver crashed. Device15 to 17 must
answer E_NOINTERFACE with a null pointer; Device14 must still be the wrapper, where Windows has it.

Run by hand: it needs the standalone, built after the add-on it embeds, so it is not in ctest.
  python tests/standalone_device_tests.py --app device_interface_app.exe --standalone mfgunlock-standalone.dll
      --agility <Microsoft.Direct3D.D3D12 1.621.0>/build/native/bin/x64/D3D12Core.dll
Windows' own D3D12 may have no ID3D12Device15, so the Agility SDK (NuGet) is needed for the test to say anything.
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
ap.add_argument('--standalone', type=pathlib.Path, required=True)
ap.add_argument('--agility', type=pathlib.Path, required=True, help="the package's x64 D3D12Core.dll")
a = ap.parse_args()
for p in (a.app, a.standalone, a.agility):
    if not p.exists():
        print(f'SKIP: {p} not found')
        sys.exit(77)

with tempfile.TemporaryDirectory(prefix='mfg-device-', ignore_cleanup_errors=True) as tmp:
    d = pathlib.Path(tmp)
    shutil.copy2(a.app, d / a.app.name)
    shutil.copy2(a.standalone, d / 'dxgi.dll')
    (d / 'D3D12').mkdir()
    shutil.copy2(a.agility, d / 'D3D12' / 'D3D12Core.dll')
    done = subprocess.run([str(d / a.app.name)], cwd=d, capture_output=True, text=True, timeout=50)
out = done.stdout
print(out.strip())
if done.returncode == 77:
    print('SKIP: no D3D12 here')
    sys.exit(77)

problems = []
if done.returncode != 0 or 'done' not in out:
    problems.append(f'the app ended with {done.returncode}')
if 'wrapped 1' not in out:
    problems.append('the device is not wrapped: the standalone did not start')
answers = {n: (int(raw, 16), int(result, 16), pointer) for n, raw, result, pointer in
           re.findall(r'device(\d+) raw (0x[0-9a-f]+) wrapper (0x[0-9a-f]+) (\w+)', out)}
if set(answers) != {'14', '15', '16', '17'}:
    problems.append('an answer is missing')
for n, (raw, result, pointer) in answers.items():
    if n == '14':
        if raw != 0:
            problems.append('the original device has no ID3D12Device14: the Agility SDK was not used')
        elif result != 0 or pointer != 'same':
            problems.append('ID3D12Device14 is there, but the wrapper did not give itself')
    elif result != 0x80004002 or pointer != 'null':
        problems.append(f'ID3D12Device{n} was not refused with E_NOINTERFACE and a null pointer')
    elif raw != 0:
        # The original device refuses it too, so this answer would say nothing about the core.
        problems.append(f'the original device has no ID3D12Device{n}: the Agility SDK was not used')
for p in problems:
    print('FAIL', p)
print('FAIL' if problems else 'PASS')
sys.exit(1 if problems else 0)
