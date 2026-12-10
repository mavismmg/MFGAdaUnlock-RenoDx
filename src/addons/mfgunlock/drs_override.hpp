// SPDX-License-Identifier: MIT
#pragma once
// 1.8.5: the Dynamic MFG multiplier ceiling, as the NVIDIA app sets it.
//
// The NVIDIA app's "Frame Generation Mode: Dynamic, Multiplier: Up to Nx"
// writes the driver profile setting 0x10562D0F ("Override maximum DLSSG
// dynamic multi frame count"). Streamline's sl.dlss_g reads it through
// NvAPI_DRS_GetSetting ("DRS limits max generated frames to %u") and hands it
// to NVIDIA's provider as DLSSG.DynamicMaxFrameCount; NVIDIA's own Dynamic MFG
// then never picks more. The addon answers that one read inside the game's
// process with the ceiling chosen in its panel. Nothing is written to the
// driver profile: the NVIDIA app and other games are unaffected, and closing
// the game undoes it. Auto (0) leaves the driver's answer unchanged.
//
// 1.12.2: the DLSS Frame Generation preset, the same way. NVIDIA's provider
// reads 0x10E41DF1 (NVAPI's NGX_DLSS_FG_OVERRIDE_RENDER_PRESET_SELECTION_ID,
// the NVIDIA app's frame generation preset) when it creates its frame
// generation endpoint, and keeps the value for the session. 1..3 are presets
// A..C; 0 is the provider's own choice. Its log names what A and B change:
// "Preset A selected, disabling UIR", "Preset B selected, enabling UIR".
// The provider caches the read, so a change applies after a restart.
#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>

#include <include/reshade.hpp>

#include "./drs_setting.hpp"
#include "./ngx_hook.hpp"

namespace mfgunlock::drsoverride {
// 0 = Auto (the driver's answer); 2..6 = the highest multiplier.
inline std::atomic<uint32_t> g_max_multiplier{0};
// The value the driver profile would give, last seen (UINT32_MAX: not read yet).
inline std::atomic<uint32_t> g_driver_value{UINT32_MAX};
inline std::atomic<uint32_t> g_answered_value{UINT32_MAX};
inline std::atomic_bool g_read_seen{false};
inline std::atomic_bool g_hooked{false};
// 1.12.2: NVAPI was found and the hook could not go in (the panel says so).
inline std::atomic_bool g_install_failed{false};

// 1.12.2: 0 = the game's or driver's preset; 1..3 = A..C.
inline std::atomic<uint32_t> g_fg_preset{0};
// The driver profile's value, last read (0 also when the profile has none; UINT32_MAX: not read yet).
inline std::atomic<uint32_t> g_fg_preset_driver{UINT32_MAX};
// What the provider was given at its last read (UINT32_MAX: not read yet).
inline std::atomic<uint32_t> g_fg_preset_read{UINT32_MAX};
// The preset this session started with (the provider reads it once).
inline std::atomic<uint32_t> g_fg_preset_startup{0};
// 1.12.2: SL_DLSS_OVERRIDE for the Streamline runtime selection (0 = untouched, 1 = on, 2 = off),
// latched at startup like the selection; read by sl.interposer inside slInit.
inline std::atomic<uint32_t> g_sl_override{0};
inline std::atomic<uint32_t> g_sl_override_driver{UINT32_MAX};
inline std::atomic<uint32_t> g_sl_override_read{UINT32_MAX};

// Whether the NvAPI_DRS_GetSetting hook is needed at all.
inline bool Wanted() {
  return g_max_multiplier.load(std::memory_order_relaxed) != 0 || g_fg_preset.load(std::memory_order_relaxed) != 0 ||
         g_sl_override.load(std::memory_order_relaxed) != 0;
}

using GetSettingFn = int(__cdecl*)(void* session, void* profile, uint32_t setting_id, void* setting);
inline GetSettingFn g_real_get_setting = nullptr;

inline std::string CallerModule(void* address) {
  HMODULE module = nullptr;
  wchar_t path[MAX_PATH]{};
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          static_cast<LPCWSTR>(address), &module) ||
      GetModuleFileNameW(module, path, MAX_PATH) == 0)
    return "unknown";
  return std::filesystem::path(path).filename().string();
}

inline void LogRead(uint32_t id, int result, uint32_t value, const Answer& answered, void* caller) {
  // One line per setting and value; DRS reads are rare (startup, mode changes).
  static std::mutex lock;
  static uint64_t seen[8]{};
  const uint64_t key = (static_cast<uint64_t>(id) << 32) ^ value ^ (answered.answer ? 0x80000000ull : 0) ^
                       (static_cast<uint64_t>(answered.value) << 20);
  {
    std::lock_guard guard(lock);
    for (auto& slot : seen) {
      if (slot == key) return;
      if (slot == 0) {
        slot = key;
        break;
      }
    }
  }
  std::ostringstream text;
  text << "mfgunlock: DRS 0x" << std::hex << id << " read by " << CallerModule(caller) << ": driver "
       << (result == 0 ? "0x" : "status ") << (result == 0 ? value : static_cast<uint32_t>(result));
  if (answered.answer) text << ", answered 0x" << answered.value;
  reshade::log::message(reshade::log::level::info, text.str().c_str());
}

inline int __cdecl HookedGetSetting(void* session, void* profile, uint32_t setting_id, void* setting) {
  const int result = g_real_get_setting(session, profile, setting_id, setting);
  if (setting == nullptr) return result;
  auto* bytes = static_cast<uint8_t*>(setting);
  uint32_t version = 0;
  std::memcpy(&version, bytes, sizeof(version));
  if (version != kSettingVersion1) return result;
  if (!IsWatched(setting_id)) return result;
  uint32_t driver_value = 0;
  if (result == kNvapiOk) std::memcpy(&driver_value, bytes + kCurrentValueOffset, sizeof(driver_value));
  const Answer answer = Decide(setting_id, result, g_max_multiplier.load(std::memory_order_relaxed),
                               g_fg_preset.load(std::memory_order_relaxed),
                               g_sl_override.load(std::memory_order_relaxed));
  if (setting_id == kDynamicMaxFrameCount) {
    g_driver_value.store(result == kNvapiOk ? driver_value : 0, std::memory_order_relaxed);
    g_read_seen.store(true, std::memory_order_release);
  }
  if (setting_id == kFgPresetSelection) {
    g_fg_preset_driver.store(result == kNvapiOk ? driver_value : 0, std::memory_order_relaxed);
    g_fg_preset_read.store(answer.answer ? answer.value : (result == kNvapiOk ? driver_value : 0),
                           std::memory_order_release);
  }
  if (setting_id == kSlDlssOverride) {
    g_sl_override_driver.store(result == kNvapiOk ? driver_value : 0, std::memory_order_relaxed);
    g_sl_override_read.store(answer.answer ? answer.value : (result == kNvapiOk ? driver_value : 0),
                             std::memory_order_release);
  }
  LogRead(setting_id, result, driver_value, answer, _ReturnAddress());
  if (!answer.answer) return result;
  if (setting_id == kDynamicMaxFrameCount) g_answered_value.store(answer.value, std::memory_order_relaxed);
  return AnswerDword(bytes, setting_id, result, answer.value);
}

// may_load: only outside the loader lock (slInit, device creation). Elsewhere
// the hook goes in only once nvapi64.dll is already mapped.
inline void TryInstall(bool may_load = false) {
  if (g_hooked.load(std::memory_order_acquire)) return;
  static std::once_flag once;
  HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
  if (nvapi == nullptr && may_load) nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (nvapi == nullptr) return;
  std::call_once(once, [nvapi] {
    using QueryFn = void*(__cdecl*)(uint32_t);
    const auto query = reinterpret_cast<QueryFn>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
    void* target = query ? query(kGetSettingId) : nullptr;
    if (target == nullptr) {
      g_install_failed.store(true, std::memory_order_release);
      reshade::log::message(reshade::log::level::warning, "mfgunlock: NvAPI_DRS_GetSetting not found; the Dynamic MFG ceiling and the frame generation preset are unavailable.");
      return;
    }
    g_real_get_setting = reinterpret_cast<GetSettingFn>(target);
    if (hook::InstallOne(reinterpret_cast<void**>(&g_real_get_setting), reinterpret_cast<void*>(&HookedGetSetting)))
      g_hooked.store(true, std::memory_order_release);
    else {
      g_install_failed.store(true, std::memory_order_release);
      reshade::log::message(reshade::log::level::warning, "mfgunlock: NvAPI_DRS_GetSetting hook failed; the Dynamic MFG ceiling and the frame generation preset are unavailable.");
    }
  });
}

inline void Uninstall() {
  if (g_hooked.load() &&
      hook::Uninstall({{"NvAPI_DRS_GetSetting", reinterpret_cast<void**>(&g_real_get_setting),
                        reinterpret_cast<void*>(&HookedGetSetting)}}))
    g_hooked.store(false);
}
}  // namespace mfgunlock::drsoverride
