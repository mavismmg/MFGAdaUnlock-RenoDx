// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: NGX in a DirectX 11 game. Two uses:
//   - the game's own DLSS Super Resolution calls feed frame generation (scene_feed/feed_host.hpp OnNgxEvaluate11);
//   - the DLSS preset chosen in the panel, which until now only DirectX 12 games got.
// Nothing is hooked without either.
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include <d3d11.h>
#include <include/reshade.hpp>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_params.h>

#include "./dlss_preset.hpp"
#include "./ngx_hook.hpp"
#include "./process_exit.h"
#include "./scene_feed/feed_host.hpp"
#include "./sl_exit.hpp"

namespace mfgunlock::ngx11 {
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using ShutdownFn = NVSDK_NGX_Result(NVSDK_CONV*)();
using Shutdown1Fn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11Device*);
inline CreateFn g_create = nullptr;
inline EvaluateFn g_evaluate = nullptr;
inline ReleaseFn g_release = nullptr;
inline ShutdownFn g_shutdown = nullptr;
inline Shutdown1Fn g_shutdown1 = nullptr;
inline std::atomic_bool g_installed{false};

inline constexpr const char* kPresetHints[] = {
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality};

inline NVSDK_NGX_Result NVSDK_CONV Create(ID3D11DeviceContext* context, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* parameters,
                                          NVSDK_NGX_Handle** handle) {
  const uint32_t selected = dlsspreset::g_selected.load(std::memory_order_relaxed);
  if (feature != NVSDK_NGX_Feature_SuperSampling || parameters == nullptr || selected == 0)
    return g_create(context, feature, parameters, handle);
  // The game's own hints go back after the call: a block may be used again.
  unsigned int saved[std::size(kPresetHints)]{};
  for (size_t i = 0; i < std::size(kPresetHints); ++i) {
    if (!NVSDK_NGX_SUCCEED(parameters->Get(kPresetHints[i], &saved[i]))) saved[i] = 0;
    parameters->Set(kPresetHints[i], static_cast<unsigned int>(selected));
  }
  const NVSDK_NGX_Result result = g_create(context, feature, parameters, handle);
  for (size_t i = 0; i < std::size(kPresetHints); ++i) parameters->Set(kPresetHints[i], saved[i]);
  dlsspreset::g_ngx_seen.store(true, std::memory_order_relaxed);
  if (dlsspreset::g_ngx_preset.exchange(selected, std::memory_order_relaxed) != selected)
    reshade::log::message(reshade::log::level::info,
                          ("mfgunlock: DLSS Super Resolution created through NGX (DirectX 11) with preset " + std::to_string(selected) + ".").c_str());
  return result;
}
inline NVSDK_NGX_Result NVSDK_CONV Evaluate(ID3D11DeviceContext* context, const NVSDK_NGX_Handle* handle,
                                            const NVSDK_NGX_Parameter* parameters, void* callback) {
  scenefeed::OnNgxEvaluate11(context, parameters);
  return g_evaluate(context, handle, parameters, callback);
}
inline NVSDK_NGX_Result NVSDK_CONV Release(NVSDK_NGX_Handle* handle) {
  if (process_exit::Underway()) return NVSDK_NGX_Result_Success;
  return g_release(handle);
}

// NGX is one for the process. A game that ends its own, often once at the start after asking what the card can do, ended
// MFG Unlock's with it, and DLSS-G was never created: 0xbad00007, not initialized (Rise of the Tomb Raider). While the
// generator runs the call is answered and not made; the game's next start of NGX finds it running. It is made as the game
// ends, once Streamline is shut down: left to NGX's own clean-up, the DirectX 11 device goes after its driver and crashes.
inline bool KeepNgx() {
  if (process_exit::Underway()) return true;
  if (!scenefeed::DlssgStarted()) return false;
  static std::atomic_bool said{false};
  slexit::g_owed.store([] {
    if (g_shutdown != nullptr) g_shutdown();
  });
  if (!said.exchange(true))
    reshade::log::message(reshade::log::level::info, "mfgunlock: the game ended its NGX (DirectX 11); kept running for DLSS-G.");
  return true;
}
inline NVSDK_NGX_Result NVSDK_CONV Shutdown() { return KeepNgx() ? NVSDK_NGX_Result_Success : g_shutdown(); }
inline NVSDK_NGX_Result NVSDK_CONV Shutdown1(ID3D11Device* device) { return KeepNgx() ? NVSDK_NGX_Result_Success : g_shutdown1(device); }

inline bool Wanted() { return dlsspreset::g_selected.load(std::memory_order_relaxed) != 0 || scenefeed::Wanted(); }
// Called now and then until _nvngx.dll is there; this module must stay loaded from here on.
inline void TryInstall() {
  if (g_installed.load(std::memory_order_acquire)) return;
  const HMODULE module = GetModuleHandleW(L"_nvngx.dll");
  if (module == nullptr || !Wanted()) return;
  static std::mutex lock;
  std::lock_guard guard(lock);
  static bool tried = false;
  if (tried) return;
  tried = true;
  const auto entry = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(module, name)); };
  g_create = reinterpret_cast<CreateFn>(entry("NVSDK_NGX_D3D11_CreateFeature"));
  g_evaluate = reinterpret_cast<EvaluateFn>(entry("NVSDK_NGX_D3D11_EvaluateFeature"));
  g_release = reinterpret_cast<ReleaseFn>(entry("NVSDK_NGX_D3D11_ReleaseFeature"));
  g_shutdown = reinterpret_cast<ShutdownFn>(entry("NVSDK_NGX_D3D11_Shutdown"));
  g_shutdown1 = reinterpret_cast<Shutdown1Fn>(entry("NVSDK_NGX_D3D11_Shutdown1"));
  if (g_create == nullptr || g_evaluate == nullptr || g_release == nullptr) return;
  HMODULE pinned = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(module), &pinned);
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&TryInstall), &pinned);
  const bool installed = hook::InstallOne(reinterpret_cast<void**>(&g_create), reinterpret_cast<void*>(&Create)) &&
                         hook::InstallOne(reinterpret_cast<void**>(&g_evaluate), reinterpret_cast<void*>(&Evaluate)) &&
                         hook::InstallOne(reinterpret_cast<void**>(&g_release), reinterpret_cast<void*>(&Release));
  if (installed && g_shutdown != nullptr) hook::InstallOne(reinterpret_cast<void**>(&g_shutdown), reinterpret_cast<void*>(&Shutdown));
  if (installed && g_shutdown1 != nullptr) hook::InstallOne(reinterpret_cast<void**>(&g_shutdown1), reinterpret_cast<void*>(&Shutdown1));
  g_installed.store(installed, std::memory_order_release);
  reshade::log::message(installed ? reshade::log::level::info : reshade::log::level::warning,
                        installed ? "mfgunlock: NGX's DirectX 11 functions hooked." : "mfgunlock: NGX's DirectX 11 functions could not be hooked.");
}
}  // namespace mfgunlock::ngx11
