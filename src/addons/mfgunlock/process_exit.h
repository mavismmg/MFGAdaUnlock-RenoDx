// SPDX-License-Identifier: MIT
// 1.13.1: from MFG-Unlocker 1.8.1 (dashdogy, MIT; scene_feed/PROVENANCE.md).
#pragma once
#include <windows.h>

// indiefix.1: whether the process is on its way out (ExitProcess has ended the other threads and Windows unloads the
// modules one after the other). NVIDIA's DLSS-G plug-in releases its features as it is unloaded, after the model they
// belong to, and the model reads memory it has given back: the game crashes as it closes (Cloud Climber and MISERY on
// an RTX 3070 Ti). Nothing needs releasing by then.
namespace process_exit
{
using InProgress = BOOLEAN(NTAPI*)();

// Looked up as this module loads: at the end nothing may be waited for that a thread already gone was holding.
inline const InProgress kInProgress = [] {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll ? reinterpret_cast<InProgress>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
}();

inline bool Underway() noexcept { return kInProgress && kInProgress() != FALSE; }
}
