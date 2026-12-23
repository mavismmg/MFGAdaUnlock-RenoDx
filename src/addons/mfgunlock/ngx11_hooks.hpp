// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: NGX in a DirectX 11 game. Two uses:
//   - the game's own DLSS Super Resolution calls feed frame generation (scene_feed/feed_host.hpp OnNgxEvaluate11);
//   - the DLSS preset chosen in the panel, which until now only DirectX 12 games got.
// Nothing is hooked without either.
#include <windows.h>

#include <atomic>
#include <cstdio>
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
// The driver's own entry, not the SDK's of the same name: it writes how many devices are left to the second argument, and
// ends the whole of NGX only when that is none.
using Shutdown1Fn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11Device*, unsigned int*);
inline CreateFn g_create = nullptr;
inline EvaluateFn g_evaluate = nullptr;
inline ReleaseFn g_release = nullptr;
inline ShutdownFn g_shutdown = nullptr;
inline Shutdown1Fn g_shutdown1 = nullptr;
inline std::atomic_bool g_installed{false};
// The device the game started NGX on: its own end of NGX is made for that device alone (End below). Passed on, never read.
inline std::atomic<ID3D11Device*> g_device{nullptr};

inline constexpr const char* kPresetHints[] = {
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality};

inline NVSDK_NGX_Result CreateWith(ID3D11DeviceContext* context, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* parameters,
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
inline NVSDK_NGX_Result NVSDK_CONV Create(ID3D11DeviceContext* context, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* parameters,
                                          NVSDK_NGX_Handle** handle) {
  const NVSDK_NGX_Result result = CreateWith(context, feature, parameters, handle);
  if (NVSDK_NGX_SUCCEED(result) && context != nullptr && g_device.load(std::memory_order_relaxed) == nullptr) {
    ID3D11Device* device = nullptr;  // NGX was started before the hooks
    context->GetDevice(&device);
    if (device != nullptr) {
      g_device.store(device, std::memory_order_release);
      device->Release();
    }
  }
  static std::atomic_int said{0};
  if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
    char line[112]{};
    std::snprintf(line, sizeof(line), "mfgunlock: the game created NGX feature %d (DirectX 11): result 0x%08x.", int(feature),
                  static_cast<unsigned>(result));
    reshade::log::message(NVSDK_NGX_SUCCEED(result) ? reshade::log::level::info : reshade::log::level::warning, line);
  }
  return result;
}
inline NVSDK_NGX_Result NVSDK_CONV Evaluate(ID3D11DeviceContext* context, const NVSDK_NGX_Handle* handle,
                                            const NVSDK_NGX_Parameter* parameters, void* callback) {
  scenefeed::OnNgxEvaluate11(context, parameters);
  const NVSDK_NGX_Result result = g_evaluate(context, handle, parameters, callback);
  static std::atomic_uint last{NVSDK_NGX_Result_Success};
  if (!NVSDK_NGX_SUCCEED(result) && last.exchange(unsigned(result), std::memory_order_relaxed) != unsigned(result)) {
    char line[96]{};
    std::snprintf(line, sizeof(line), "mfgunlock: the game's DLSS call (DirectX 11) failed: 0x%08x.", static_cast<unsigned>(result));
    reshade::log::message(reshade::log::level::warning, line);
  }
  return result;
}
inline NVSDK_NGX_Result NVSDK_CONV Release(NVSDK_NGX_Handle* handle) {
  if (process_exit::Underway()) return NVSDK_NGX_Result_Success;
  return g_release(handle);
}

using InitFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D11Device*, void*, void*);
using InitProjectFn = NVSDK_NGX_Result(NVSDK_CONV*)(const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, ID3D11Device*, void*, void*);
inline InitFn g_init = nullptr, g_init_ext = nullptr;
inline InitProjectFn g_init_project = nullptr;
inline void NoteInit(ID3D11Device* device, NVSDK_NGX_Result result) {
  if (NVSDK_NGX_SUCCEED(result)) g_device.store(device, std::memory_order_release);
  static std::atomic_int said{0};
  if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
    char line[96]{};
    std::snprintf(line, sizeof(line), "mfgunlock: the game started NGX (DirectX 11): result 0x%08x.", static_cast<unsigned>(result));
    reshade::log::message(NVSDK_NGX_SUCCEED(result) ? reshade::log::level::info : reshade::log::level::warning, line);
  }
}
// The last two change places from one entry to the other; both fit a register.
inline NVSDK_NGX_Result NVSDK_CONV Init(unsigned long long app, const wchar_t* path, ID3D11Device* device, void* a, void* b) {
  const NVSDK_NGX_Result result = g_init(app, path, device, a, b);
  NoteInit(device, result);
  return result;
}
inline NVSDK_NGX_Result NVSDK_CONV InitExt(unsigned long long app, const wchar_t* path, ID3D11Device* device, void* a, void* b) {
  const NVSDK_NGX_Result result = g_init_ext(app, path, device, a, b);
  NoteInit(device, result);
  return result;
}
inline NVSDK_NGX_Result NVSDK_CONV InitProject(const char* project, NVSDK_NGX_EngineType engine, const char* version, const wchar_t* path,
                                               ID3D11Device* device, void* a, void* b) {
  const NVSDK_NGX_Result result = g_init_project(project, engine, version, path, device, a, b);
  NoteInit(device, result);
  return result;
}

// NGX is one for the process. A game that ends its own, often once at the start after asking what the card can do, ended
// MFG Unlock's with it, and DLSS-G was never created: 0xbad00007, not initialized (Rise of the Tomb Raider). While the
// generator runs only the game's device is ended. Not ending even that left NGX on a device that is gone: the game's DLSS
// was then refused with the same 0xbad00007, and the game drew no scene at all.
inline NVSDK_NGX_Result End(ID3D11Device* device, unsigned int* left) {
  unsigned int unread = 0;
  if (left == nullptr) left = &unread;
  if (process_exit::Underway()) return NVSDK_NGX_Result_Success;
  ID3D11Device* own = device != nullptr ? device : g_device.load(std::memory_order_acquire);
  if (!scenefeed::DlssgStarted() || g_shutdown1 == nullptr)
    return device != nullptr && g_shutdown1 != nullptr ? g_shutdown1(device, left) : g_shutdown();
  if (own == nullptr) return NVSDK_NGX_Result_Success;  // it never started NGX here
  g_device.store(nullptr, std::memory_order_release);
  const NVSDK_NGX_Result result = g_shutdown1(own, left);
  static std::atomic_bool said{false};
  if (!said.exchange(true)) {
    char line[144]{};
    std::snprintf(line, sizeof(line), "mfgunlock: the game ended its NGX (DirectX 11): ended for its device only, DLSS-G stays; %u left, result 0x%08x.",
                  *left, static_cast<unsigned>(result));
    reshade::log::message(reshade::log::level::info, line);
  }
  return result;
}
inline NVSDK_NGX_Result NVSDK_CONV Shutdown() { return End(nullptr, nullptr); }
inline NVSDK_NGX_Result NVSDK_CONV Shutdown1(ID3D11Device* device, unsigned int* left) { return End(device, left); }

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
  g_init = reinterpret_cast<InitFn>(entry("NVSDK_NGX_D3D11_Init"));
  g_init_ext = reinterpret_cast<InitFn>(entry("NVSDK_NGX_D3D11_Init_Ext"));
  g_init_project = reinterpret_cast<InitProjectFn>(entry("NVSDK_NGX_D3D11_Init_ProjectID"));
  if (g_create == nullptr || g_evaluate == nullptr || g_release == nullptr) return;
  HMODULE pinned = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(module), &pinned);
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&TryInstall), &pinned);
  const bool installed = hook::InstallOne(reinterpret_cast<void**>(&g_create), reinterpret_cast<void*>(&Create)) &&
                         hook::InstallOne(reinterpret_cast<void**>(&g_evaluate), reinterpret_cast<void*>(&Evaluate)) &&
                         hook::InstallOne(reinterpret_cast<void**>(&g_release), reinterpret_cast<void*>(&Release));
  if (installed && g_shutdown != nullptr) hook::InstallOne(reinterpret_cast<void**>(&g_shutdown), reinterpret_cast<void*>(&Shutdown));
  if (installed && g_shutdown1 != nullptr) hook::InstallOne(reinterpret_cast<void**>(&g_shutdown1), reinterpret_cast<void*>(&Shutdown1));
  if (installed && g_init != nullptr) hook::InstallOne(reinterpret_cast<void**>(&g_init), reinterpret_cast<void*>(&Init));
  if (installed && g_init_ext != nullptr) hook::InstallOne(reinterpret_cast<void**>(&g_init_ext), reinterpret_cast<void*>(&InitExt));
  if (installed && g_init_project != nullptr) hook::InstallOne(reinterpret_cast<void**>(&g_init_project), reinterpret_cast<void*>(&InitProject));
  g_installed.store(installed, std::memory_order_release);
  reshade::log::message(installed ? reshade::log::level::info : reshade::log::level::warning,
                        installed ? "mfgunlock: NGX's DirectX 11 functions hooked." : "mfgunlock: NGX's DirectX 11 functions could not be hooked.");
}
}  // namespace mfgunlock::ngx11
