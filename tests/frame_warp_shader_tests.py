# SPDX-License-Identifier: MIT
"""1.13.0 (Frame Warp): every compute shader frame_warp_runtime.hpp compiles in the game (D3DCompile, cs_5_0)
compiles here with the Windows SDK's fxc, so a mistake shows before a game logs that a pass is off.
Skipped (exit 0) where no fxc is installed."""
import glob
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = os.path.join(HERE, "..", "src", "addons", "mfgunlock", "frame_warp_runtime.hpp")


def find_fxc():
    roots = glob.glob(r"C:\Program Files (x86)\Windows Kits\10\bin\10.*\x64\fxc.exe")
    return sorted(roots)[-1] if roots else None


def main():
    fxc = find_fxc()
    if fxc is None:
        print("frame_warp_shader_tests: no fxc, skipped")
        return 0
    text = open(SOURCE, encoding="utf-8").read()
    shaders = re.findall(r'static constexpr char (k\w+Shader)\[\] = R"\((.*?)\)";', text, re.S)
    if len(shaders) < 5:
        print("FAIL found only %d shaders" % len(shaders))
        return 1
    failed = 0
    with tempfile.TemporaryDirectory() as folder:
        for name, body in shaders:
            path = os.path.join(folder, name + ".hlsl")
            open(path, "w", encoding="utf-8").write(body)
            run = subprocess.run([fxc, "/nologo", "/T", "cs_5_0", "/E", "main", "/O3", "/Fo", path + ".cso", path],
                                 capture_output=True, text=True)
            if run.returncode != 0:
                failed += 1
                print("FAIL %s:\n%s" % (name, run.stdout + run.stderr))
    if failed:
        return 1
    print("frame_warp_shader_tests: %d shaders compile" % len(shaders))
    return 0


if __name__ == "__main__":
    sys.exit(main())
