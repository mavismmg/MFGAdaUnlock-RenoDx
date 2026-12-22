// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: the game ends while MFG Unlock's own Streamline still generates frames.
//
// A game that ends without destroying its swap chain leaves DLSS-G's resources to the plug-in's own clean-up, which
// Windows runs after sl.common's: sl.dlss_g then read freed state and the game crashed as it closed (access violation in
// sl_common, 8 of 8 runs of ngx_sr_app and scene_app --abrupt). A game with Streamline of its own turns DLSS-G off
// first; here nobody else can. So ExitProcess does it, before Windows stops the threads and takes the loader lock, on
// a thread of its own and for a bounded time: a Streamline that does not answer must not keep the game open.
#include <windows.h>

#include <atomic>

#include <sl.h>
#include <sl_dlss_g.h>

#include <include/reshade.hpp>

#include "./ngx_hook.hpp"

namespace mfgunlock::slexit {
inline constexpr DWORD kPatienceMs = 1500;
// The last frames are still in the plug-in's own threads when the game asks to end. Freed under them, one crashed
// in 3 of 24 runs. Nothing says when they are through, so they get the time of a few slow frames.
inline constexpr DWORD kLastFramesMs = 150;
inline std::atomic<HMODULE> g_module{nullptr};
inline std::atomic<uint32_t> g_presents{0};  // seen by ReShade, generated frames included
inline std::atomic<void (*)()> g_owed{nullptr};  // what waited for Streamline to be shut down (ngx11_hooks.hpp)
using ExitProcessFn = void(WINAPI*)(UINT);
inline ExitProcessFn g_exit = nullptr;

inline DWORD WINAPI TurnOff(void*) {
  __try {
    const HMODULE module = g_module.load();
    const auto function = reinterpret_cast<PFun_slGetFeatureFunction*>(GetProcAddress(module, "slGetFeatureFunction"));
    const auto release = reinterpret_cast<PFun_slFreeResources*>(GetProcAddress(module, "slFreeResources"));
    const auto shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(module, "slShutdown"));
    void* options = nullptr;
    if (function != nullptr && function(sl::kFeatureDLSS_G, "slDLSSGSetOptions", options) == sl::Result::eOk && options != nullptr) {
      const sl::ViewportHandle viewport{0};
      sl::DLSSGOptions off{};
      off.mode = sl::DLSSGMode::eOff;
      reinterpret_cast<PFun_slDLSSGSetOptions*>(options)(viewport, off);
      // slDLSSGGetState repeats its last count once nothing is presented: ReShade's own event tells.
      Sleep(kLastFramesMs / 3);
      const uint32_t before = g_presents.load();
      Sleep(kLastFramesMs - kLastFramesMs / 3);
      const bool still = before == 0 || g_presents.load() != before;
      if (release != nullptr) release(sl::kFeatureDLSS_G, viewport);
      // The plug-in's own clean-up as Windows unloads it still reads sl.common's freed state (1 crash and 2 hangs in 100
      // runs). Shut down here, it has none left to do. Not under a thread that still presents: it is in the plug-in's code.
      const bool ended = !still && shutdown != nullptr && shutdown() == sl::Result::eOk;
      if (const auto owed = g_owed.load(); ended && owed != nullptr) owed();
      reshade::log::message(reshade::log::level::info, ended ? "mfgunlock: the game ends; Streamline was shut down first."
                                                             : "mfgunlock: the game ends; DLSS-G was turned off first.");
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {}
  return 0;
}
inline void WINAPI Exit(UINT code) {
  static std::atomic_bool once{false};
  if (g_module.load() != nullptr && !once.exchange(true))
    if (const HANDLE thread = CreateThread(nullptr, 0, &TurnOff, nullptr, 0, nullptr)) {
      WaitForSingleObject(thread, kPatienceMs);
      CloseHandle(thread);
    }
  g_exit(code);
}
// Our sl.interposer.dll started. The addon stays loaded from here on, so the hook is never removed.
inline void Watch(HMODULE interposer) {
  if (interposer == nullptr || g_module.exchange(interposer) != nullptr) return;
  HMODULE kept = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&Exit), &kept)) return;
  g_exit = reinterpret_cast<ExitProcessFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "ExitProcess"));
  if (g_exit == nullptr || !hook::InstallOne(reinterpret_cast<void**>(&g_exit), reinterpret_cast<void*>(&Exit))) g_module.store(nullptr);
}
}  // namespace mfgunlock::slexit
