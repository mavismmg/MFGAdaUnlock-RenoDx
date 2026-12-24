# SPDX-License-Identifier: MIT
# 1.12.2 (item 4, stage 2): prepares ReShade's source (BSD-3-Clause, crosire) for the standalone build.
#
#   prepare_core.py <reshade source> <out dir> <standalone dir> <fxc.exe> <version>
#
# Copies the tree to <out dir>/reshade (once per input), writes res/version.h, compiles the 7 shaders
# with fxc, applies the patches below (each must apply exactly once, or nothing is built), and generates
# the export table: <out dir>/gen/exports.def, stubs.asm and export_table.cpp.
#
# The patches keep ReShade's hooking core and its ImGui overlay and turn off everything else:
#   - DllMain is renamed ReShadeCoreDllMain: standalone_main.cpp decides first whether the core starts;
#   - its own ini and log: MFGUnlock-Core.ini / .log, so a ReShade.ini of an uninstalled ReShade is ignored;
#   - it starts without that ini (ReShade only starts by itself when its ini exists);
#   - no effects are loaded, no splash, no update check, no screenshot key; ReShade's menu opens (Home)
#     only when other add-ons are loaded, for their settings;
#   - no built-in add-ons; the embedded MFG Unlock first, then the add-ons beside this DLL, except other
#     MFG Unlock files;
#   - its own exports are stubs (stubs.asm) that the core pairs with its real functions.
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

PATCHES = [
    ("source/dll_main.cpp",
     "BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID)",
     "BOOL APIENTRY ReShadeCoreDllMain(HMODULE hModule, DWORD fdwReason, LPVOID)"),
    ("source/dll_main.cpp",
     "if (default_base_to_target_executable_path && !GetEnvironmentVariableW(L\"RESHADE_DISABLE_LOADING_CHECK\", nullptr, 0))",
     "if (false) // MFG Unlock core: starts without its ini"),
    ("source/dll_main.cpp",
     "g_target_executable_path.parent_path() / L\"ReShade.ini\"",
     "g_target_executable_path.parent_path() / L\"MFGUnlock-Core.ini\""),
    # 2.0.0: the start before keeps its log, as MFGUnlock-Core.log.prev: the next start erased what told of a crash.
    # It fails, and nothing is lost, while another process of the game writes the log.
    ("source/dll_main.cpp",
     "\t\t\t\tif (!reshade::log::open_log_file(log_path, ec))\n\t\t\t\t{",
     "\t\t\t\tMoveFileExW(log_path.c_str(), std::filesystem::path(log_path).replace_extension(L\".log.prev\").c_str(), MOVEFILE_REPLACE_EXISTING);\n\t\t\t\tif (!reshade::log::open_log_file(log_path, ec))\n\t\t\t\t{"),
    ("source/ini_file.cpp",
     "g_reshade_base_path / L\"ReShade.ini\"",
     "g_reshade_base_path / L\"MFGUnlock-Core.ini\""),
    # Add-ons: none built in; only the folder the embedded add-on is unpacked to.
    ("source/addon_manager.cpp",
     "#if 1\n\t{\taddon_info &info = addon_loaded_info.emplace_back();\n\t\tinfo.name = \"Generic Depth\";",
     "#if 0\n\t{\taddon_info &info = addon_loaded_info.emplace_back();\n\t\tinfo.name = \"Generic Depth\";"),
    ("source/addon_manager.cpp",
     "#if 1\n\tunregister_addon_depth();",
     "#if 0\n\tunregister_addon_depth();"),
    ("source/addon_manager.cpp",
     "\tstd::filesystem::path addon_search_path = g_reshade_base_path;\n\tif (config.get(\"ADDON\", \"AddonPath\", addon_search_path))\n\t\taddon_search_path = g_reshade_base_path / addon_search_path;\n\n\tlog::message(log::level::info, \"Searching for add-ons",
     "\textern std::filesystem::path mfgunlock_embedded_addon_folder();\n\textern std::vector<std::filesystem::path> mfgunlock_core_addon_files();\n\tstd::filesystem::path addon_search_path = mfgunlock_embedded_addon_folder();\n\n\tlog::message(log::level::info, \"Searching for add-ons"),
    # The embedded add-on first, then the other add-ons beside this DLL (never another MFG Unlock).
    ("source/addon_manager.cpp",
     "\tfor (std::filesystem::path path : std::filesystem::directory_iterator(addon_search_path, std::filesystem::directory_options::skip_permission_denied, ec))",
     "\tfor (std::filesystem::path path : mfgunlock_core_addon_files())"),
    # ID3D12Device15 to 17 are not wrapped (the lookup ends at ID3D12Device14), so passing the query through
    # would hand out the raw device, whose TryCreateShaderResourceView then writes through a CPU handle in
    # ReShade's encoding and faults in the driver. Refused: the caller keeps the wrapped path. To be dropped
    # with a ReShade that wraps them (6.8.0 for 15, 6.9.0 for 16 and 17, where the IDs below come from).
    ("source/d3d12/d3d12_device.cpp",
     "\t// Unimplemented interfaces:\n\t//   ID3D12DebugDevice  {3FEBD6DD",
     "\t// MFG Unlock core: not wrapped, so not given out raw\n"
     "\tif (riid == IID{ 0x76cff76f, 0x1e9b, 0x4450, { 0x8c, 0xdc, 0x34, 0xf1, 0xaf, 0x78, 0x8e, 0x5b } } || // ID3D12Device15\n"
     "\t\triid == IID{ 0xb34a50dd, 0xe102, 0x428f, { 0x82, 0xa0, 0x82, 0x29, 0x4a, 0x27, 0xbb, 0xe6 } } || // ID3D12Device16\n"
     "\t\triid == IID{ 0x42f64b44, 0x6264, 0x4a04, { 0xb6, 0x44, 0x34, 0xff, 0x8d, 0x28, 0x0c, 0x1a } })   // ID3D12Device17\n"
     "\t{\n\t\t*ppvObj = nullptr;\n\t\treturn E_NOINTERFACE;\n\t}\n\n"
     "\t// Unimplemented interfaces:\n\t//   ID3D12DebugDevice  {3FEBD6DD"),
    # Effects, menu, splash, update check, screenshot key.
    ("source/runtime.cpp",
     "\tif (_frame_count == 0 && !_no_reload_on_init)\n\t\treload_effects();",
     "\t// MFG Unlock core: no effects are loaded"),
    ("source/runtime.cpp",
     "void reshade::runtime::reload_effects(bool force_load_all)\n{\n",
     "void reshade::runtime::reload_effects(bool force_load_all)\n{\n\tif (_frame_count >= 0) // MFG Unlock core: no effects\n\t\treturn;\n"),
    ("source/runtime.cpp",
     "\tcheck_for_update();\n\n\t// Default shortcut PrtScrn\n\t_screenshot_key_data[0] = 0x2C;",
     "\t// MFG Unlock core: no update check, no screenshot key\n\t_screenshot_key_data[0] = 0;"),
    ("source/runtime_gui.cpp",
     "else if (!_ignore_shortcuts && _input->is_key_pressed(_overlay_key_data, _force_shortcut_modifiers) && _imgui_context->ActiveId == 0)\n\t\t\tshow_overlay = !_show_overlay;",
     "else if (mfgunlock_core_menu_enabled() && !_ignore_shortcuts && _input->is_key_pressed(_overlay_key_data, _force_shortcut_modifiers) && _imgui_context->ActiveId == 0) // MFG Unlock core: only with other add-ons\n\t\t\tshow_overlay = !_show_overlay;"),
    ("source/runtime_gui.cpp",
     "\tbool show_overlay = _show_overlay;\n",
     "\textern bool mfgunlock_core_menu_enabled();\n\tbool show_overlay = _show_overlay;\n"),
    # No effects: ReShade's tutorial on them is skipped.
    ("source/runtime_gui.cpp",
     "\tif (!global_config().get(\"OVERLAY\", \"TutorialProgress\", _tutorial_index))\n\t\tconfig.get(\"OVERLAY\", \"TutorialProgress\", _tutorial_index);",
     "\t_tutorial_index = 4; // MFG Unlock core: no effects, no tutorial"),
    ("source/runtime_gui.cpp",
     "const bool show_splash_window = _show_splash && (",
     "const bool show_splash_window = false && _show_splash && ("),
    # The core's own exports are stubs: give the hook manager the real functions behind them.
    ("source/hook_manager.cpp",
     "\treturn exports;\n}\n\nstatic bool install_internal",
     "\tif (handle == g_module_handle)\n\t\tfor (module_export &symbol : exports)\n\t\t\tsymbol.address = mfgunlock_core_export(symbol.name, symbol.address);\n\n\treturn exports;\n}\n\nstatic bool install_internal"),
    ("source/hook_manager.cpp",
     "extern HMODULE g_module_handle;\n",
     "extern HMODULE g_module_handle;\nextern \"C\" void *mfgunlock_core_export(const char *name, void *stub);\n"),
    # The export table replaces ReShade's .def; the opening-overlay key is listed but unused.
    ("CMakeLists.txt",
     "  res/exports.def\n",
     ""),
    # 2.1.0: the helper of a 32-bit game (scene_feed/game32) has the game's window and no messages of it: the game's side
    # sends them. That one other process is served, and only once the helper named it.
    ("source/input.cpp",
     "\tif (process_id != GetCurrentProcessId())\n",
     "\tif (process_id != GetCurrentProcessId() && process_id != s_served_process.load())\n"),
    ("source/input.cpp",
     "static std::atomic<bool> s_block_mouse = false;\n",
     "static std::atomic<DWORD> s_served_process = 0; // MFG Unlock core: the 32-bit game's, in its helper\nstatic std::atomic<bool> s_block_mouse = false;\n"),
    ("source/input.cpp",
     "extern \"C\" BOOL WINAPI HookGetMessageA(",
     "extern \"C\" __declspec(dllexport) unsigned MFGUnlockCoreInput(DWORD game, const MSG *message)\n{\n"
     "\ts_served_process = game;\n\tif (message != nullptr)\n\t\treshade::input::handle_window_message(message);\n"
     "\treturn (s_block_mouse ? 1u : 0u) | (s_block_keyboard ? 2u : 0u) | (s_block_cursor_warping ? 4u : 0u);\n}\n\n"
     "extern \"C\" BOOL WINAPI HookGetMessageA("),
    ("source/input.cpp",
     "\t\tif (device.usUsagePage != 1 || device.hwndTarget == nullptr)\n",
     "\t\tif (device.usUsagePage != 1 || device.hwndTarget == nullptr || GetPropW(device.hwndTarget, L\"MFGUnlockOwnInput\") != nullptr) // MFG Unlock core: not the game's\n"),
    # input_gamepad.cpp calls XInput, which ReShade's own build gets from its solution, not from CMake.
    ("CMakeLists.txt",
     "OpenVR OpenXR stb utfcpp VMA Windows)",
     "OpenVR OpenXR stb utfcpp VMA Windows xinput9_1_0)"),
]

# Ordinals of the hidden exports for the core's functions (ReShade's own ordinals end below 200).
REAL_ORDINAL_BASE = 2000

SHADERS = [
    ("copy_ps", "ps_4_0"), ("fullscreen_vs", "vs_4_0"),
    ("imgui_ps_3_0", "ps_3_0"), ("imgui_ps_4_0", "ps_4_0"),
    ("imgui_vs_3_0", "vs_3_0"), ("imgui_vs_4_0", "vs_4_0"),
    ("mipmap_cs_5_0", "cs_5_0"),
]

# System DLLs of the export groups in ReShade's exports.def, for the stubs when the core is off.
GROUP_DLL = {
    "d2d1.dll": "d2d1.dll", "d3d9.dll": "d3d9.dll", "d3d10.dll": "d3d10.dll", "d3d10_1.dll": "d3d10_1.dll",
    "d3d11.dll": "d3d11.dll", "d3d12.dll": "d3d12.dll", "ddraw.dll": "ddraw.dll", "dxgi.dll": "dxgi.dll",
    "opengl32.dll": "opengl32.dll", "openxr_loader.dll": "", "openvr_api.dll": "", "vulkan-1.dll": "vulkan-1.dll",
    "user32.dll": "user32.dll", "ws2_32.dll": "ws2_32.dll", "dinput.dll": "dinput.dll", "dinput8.dll": "dinput8.dll",
}


def digest(paths):
    h = hashlib.sha256()
    for p in paths:
        h.update(Path(p).read_bytes())
    return h.hexdigest()


def copy_tree(src: Path, dst: Path):
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(src, dst, ignore=shutil.ignore_patterns(".git", "__pycache__", "*.pyc", "build", "*.cso"))


def apply_patches(root: Path):
    for rel, old, new in PATCHES:
        p = root / rel
        text = p.read_text(encoding="utf-8")
        norm = text.replace("\r\n", "\n")
        count = norm.count(old)
        if count != 1:
            sys.exit(f"prepare_core: patch for {rel} matched {count} times: {old[:80]!r}")
        p.write_text(norm.replace(old, new), encoding="utf-8", newline="\n")


def parse_def(path: Path):
    """ReShade's exports: (name, suffix such as '@7 NONAME PRIVATE', group dll)."""
    entries, group = [], ""
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line == "EXPORTS":
            continue
        if line.startswith(";"):
            m = re.match(r";\s*([A-Za-z0-9_\-\.]+\.dll)", line)
            if m:
                group = m.group(1).lower()
            continue
        # "Name = Internal @n PRIVATE": the export's name and the function behind it differ.
        m = re.match(r"(\w+)\s*(?:=\s*(\w+))?\s*(.*)$", line)
        entries.append((m.group(1), m.group(3).strip(), group, m.group(2) or m.group(1)))
    return entries


def parse_forward(path: Path):
    """name per line; the system DLL is the file's stem (forward_winmm.txt: winmm.dll)."""
    dll = path.stem.split("_", 1)[1] + ".dll"
    return [(n.strip(), dll) for n in path.read_text(encoding="utf-8").splitlines() if n.strip() and not n.startswith("#")]


def generate(root: Path, gen: Path, standalone: Path):
    gen.mkdir(parents=True, exist_ok=True)
    core = parse_def(root / "res" / "exports.def")
    names = {n for n, _, _, _ in core}
    forward = []
    for f in sorted(standalone.glob("forward_*.txt")):
        for n, dll in parse_forward(f):
            if n not in names:
                names.add(n)
                forward.append((n, dll))
    # (export name, def suffix, system DLL, function behind it or None when only forwarded)
    entries = [(n, suffix, GROUP_DLL.get(g, ""), fn) for n, suffix, g, fn in core] + [(n, "PRIVATE", dll, None) for n, dll in forward]

    with open(gen / "exports.def", "w", encoding="utf-8", newline="\n") as f:
        f.write("EXPORTS\n")
        for i, (name, suffix, _, _) in enumerate(entries):
            f.write(f"\t{name}=mfgs_{i} {suffix}\n")
        # The core's functions, by ordinal and without a name. The linker finds them as ReShade's own .def
        # did, C or C++ (some Vulkan entry points are C++), and the core asks for them with GetProcAddress.
        for i, (_, _, _, fn) in enumerate(entries):
            if fn:
                f.write(f"\tmfgx_{i}={fn} @{REAL_ORDINAL_BASE + i} NONAME PRIVATE\n")

    with open(gen / "stubs.asm", "w", encoding="utf-8", newline="\n") as f:
        f.write("; Generated by prepare_core.py. Each export jumps through its slot; a slot starts at its resolver.\n")
        f.write("EXTERN mfgunlock_core_resolve:PROC\n.code\n")
        for i in range(len(entries)):
            f.write(f"mfgs_{i} PROC\n\tjmp qword ptr [mfgunlock_core_slots + {i * 8}]\nmfgs_{i} ENDP\n")
            f.write(f"mfgr_{i} PROC\n\tmov eax, {i}\n\tjmp mfgr_common\nmfgr_{i} ENDP\n")
        # Saves the argument registers, asks for the target, restores them and jumps there.
        f.write("""mfgr_common PROC
\tpush rcx
\tpush rdx
\tpush r8
\tpush r9
\tsub rsp, 104
\tmovdqu xmmword ptr [rsp + 32], xmm0
\tmovdqu xmmword ptr [rsp + 48], xmm1
\tmovdqu xmmword ptr [rsp + 64], xmm2
\tmovdqu xmmword ptr [rsp + 80], xmm3
\tmov ecx, eax
\tcall mfgunlock_core_resolve
\tmovdqu xmm0, xmmword ptr [rsp + 32]
\tmovdqu xmm1, xmmword ptr [rsp + 48]
\tmovdqu xmm2, xmmword ptr [rsp + 64]
\tmovdqu xmm3, xmmword ptr [rsp + 80]
\tadd rsp, 104
\tpop r9
\tpop r8
\tpop rdx
\tpop rcx
\tjmp rax
mfgr_common ENDP
""")
        f.write("PUBLIC mfgr_table\n.const\nmfgr_table LABEL QWORD\n")
        for i in range(len(entries)):
            f.write(f"\tDQ mfgr_{i}\n")
        # The slots start at the resolvers: the CRT's start-up, or this DLL's own imports of version.dll and
        # winmm.dll when it is installed under one of those names, may call an export before DllMain runs.
        f.write("PUBLIC mfgunlock_core_slots\n.data\nmfgunlock_core_slots LABEL QWORD\n")
        for i in range(len(entries)):
            f.write(f"\tDQ mfgr_{i}\n")
        f.write("END\n")

    with open(gen / "export_table.cpp", "w", encoding="utf-8", newline="\n") as f:
        f.write("// Generated by prepare_core.py: the core's exports, the hidden ordinal of the function behind each\n")
        f.write("// (0 for a forwarded one), and the system DLL a stub forwards to when the core is off.\n")
        f.write("#include \"standalone_exports.hpp\"\n\n")
        f.write(f"namespace mfgunlock::core {{\nconst ExportEntry kExports[] = {{\n")
        for i, (name, suffix, dll, fn) in enumerate(entries):
            m = re.search(r"@(\d+)", suffix)
            f.write(f"\t{{\"{name}\", {REAL_ORDINAL_BASE + i if fn else 0}, \"{dll}\", {m.group(1) if m else 0}}},\n")
        f.write(f"}};\nconst unsigned kExportCount = {len(entries)};\n}}  // namespace mfgunlock::core\n")
    return len(entries)


def main():
    src, out, standalone, fxc, version = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4], sys.argv[5]
    root = out / "reshade"
    stamp = out / "prepared.json"
    inputs = [Path(__file__), *sorted(standalone.glob("forward_*.txt")), src / "res" / "exports.def", src / "source" / "dll_main.cpp"]
    key = {"digest": digest(inputs), "version": version, "src": str(src)}
    if stamp.exists() and json.loads(stamp.read_text()) == key and (out / "gen" / "exports.def").exists():
        return
    copy_tree(src, root)
    v = version.split(".") + ["0"] * 4
    (root / "res" / "version.h").write_text(
        "#pragma once\n"
        f"#define VERSION_FULL {'.'.join(v[:4])}\n#define VERSION_MAJOR {v[0]}\n#define VERSION_MINOR {v[1]}\n"
        f"#define VERSION_REVISION {v[2]}\n#define VERSION_BUILD {v[3]}\n"
        f"#define VERSION_STRING_FILE \"{'.'.join(v[:4])}\"\n#define VERSION_STRING_PRODUCT \"{'.'.join(v[:3])} MFG Unlock core\"\n",
        encoding="utf-8")
    for name, profile in SHADERS:
        hlsl = root / "res" / "shaders" / f"{name}.hlsl"
        cso = hlsl.with_suffix(".cso")
        subprocess.run([fxc, "/nologo", "/T", profile, "/E", "main", "/O3", "/Fo", str(cso), str(hlsl)], check=True,
                       stdout=subprocess.DEVNULL)
    apply_patches(root)
    count = generate(root, out / "gen", standalone)
    stamp.write_text(json.dumps(key))
    print(f"prepare_core: ReShade core prepared, {count} exports")


if __name__ == "__main__":
    main()
