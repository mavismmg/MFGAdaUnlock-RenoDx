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
//
// 2.0.0: both also change while the game runs (addon_live_settings.inl), when
// NVIDIA's files are recognized; what is answered here is where they start.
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
#include <vector>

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
// 2.1.0: the NVIDIA app's frame generation mode and Dynamic target, as NVIDIA's runtime read them (0: not set).
inline std::atomic<uint32_t> g_app_mode{0}, g_app_target{0};
// 1.12.2: NVAPI was found and the hook could not go in (the panel says so).
inline std::atomic_bool g_install_failed{false};

// 1.12.2: 0 = the game's or driver's preset; 1..3 = A..C.
inline std::atomic<uint32_t> g_fg_preset{0};
// The driver profile's value, last read (0 also when the profile has none; UINT32_MAX: not read yet).
inline std::atomic<uint32_t> g_fg_preset_driver{UINT32_MAX};
// What the provider was given at its last read (UINT32_MAX: not read yet).
inline std::atomic<uint32_t> g_fg_preset_read{UINT32_MAX};
// The preset in use (the provider reads it once; 2.0.0: or a live change).
inline std::atomic<uint32_t> g_fg_preset_startup{0};
// 1.12.2: SL_DLSS_OVERRIDE for the Streamline runtime selection (0 = untouched, 1 = on, 2 = off),
// latched at startup like the selection; read by sl.interposer inside slInit.
inline std::atomic<uint32_t> g_sl_override{0};
inline std::atomic<uint32_t> g_sl_override_driver{UINT32_MAX};
inline std::atomic<uint32_t> g_sl_override_read{UINT32_MAX};

// 2.0.0 (addon_live_settings.inl): the ceiling is answered with Auto too, so it can change later. Set at load.
inline std::atomic_bool g_ceiling_live{false};
// Every ceiling given to a sl.dlss_g so far (bit n: n generated frames), and how many reads there were.
inline std::atomic<uint32_t> g_ceiling_given{0};
inline std::atomic<uint32_t> g_ceiling_reads{0};
// The providers that read the frame generation preset, and whether the last read was answered here (their own
// cache then holds this answer, not the driver's).
inline std::atomic<HMODULE> g_fg_preset_readers[4]{};
inline std::atomic_bool g_fg_preset_answered{false};
inline std::atomic_bool g_fg_preset_driver_found{false};
inline void NotePresetReader(void* caller) {
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          static_cast<LPCWSTR>(caller), &module))
    return;
  for (auto& slot : g_fg_preset_readers) {
    HMODULE empty = nullptr;
    if (slot.load(std::memory_order_acquire) == module || slot.compare_exchange_strong(empty, module)) return;
  }
}

// 2.0.0: the NVIDIA app's Super Resolution [0] and Ray Reconstruction [1] presets. `chosen`: the panel has one of its
// own; `taken`: the model was told there is no override, so the panel's choice reaches it.
struct NgxPreset {
  std::atomic_bool chosen{false}, taken{false};
  std::atomic<uint32_t> driver{UINT32_MAX};  // the app's; 0: none; UINT32_MAX: not read yet
  bool AppWins() const {
    const uint32_t value = driver.load(std::memory_order_acquire);
    return value != 0 && value != UINT32_MAX && !taken.load(std::memory_order_relaxed);
  }
};
inline NgxPreset g_ngx_presets[2];

// Whether the NvAPI_DRS_GetSetting hook is needed at all.
inline bool Wanted() {
  return g_ceiling_live.load(std::memory_order_relaxed) || g_max_multiplier.load(std::memory_order_relaxed) != 0 || g_fg_preset.load(std::memory_order_relaxed) != 0 ||
         g_sl_override.load(std::memory_order_relaxed) != 0 || g_ngx_presets[0].chosen.load(std::memory_order_relaxed) ||
         g_ngx_presets[1].chosen.load(std::memory_order_relaxed);
}

using GetSettingFn = int(__cdecl*)(void* session, void* profile, uint32_t setting_id, void* setting);
inline GetSettingFn g_real_get_setting = nullptr;
using GetGlobalProfileFn = int(__cdecl*)(void* session, void** profile);
inline GetGlobalProfileFn g_get_global_profile = nullptr;

// 2.0.0: a setting the game's profile does not have, in the global profile. Streamline asks there next, and only
// when the first read finds nothing, which an answer of ours would hide.
inline bool GlobalValue(void* session, uint32_t setting_id, uint32_t& value) {
  void* profile = nullptr;
  if (g_get_global_profile == nullptr || g_get_global_profile(session, &profile) != kNvapiOk || profile == nullptr) return false;
  std::vector<uint8_t> setting(kSettingSize);
  std::memcpy(setting.data(), &kSettingVersion1, sizeof(kSettingVersion1));
  if (g_real_get_setting(session, profile, setting_id, setting.data()) != kNvapiOk) return false;
  std::memcpy(&value, setting.data() + kCurrentValueOffset, sizeof(value));
  return true;
}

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
  static uint64_t seen[12]{};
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

// 2.0.0 (scene_feed/feed_host.hpp OnDrsRead): NGX's question whether it may take NVIDIA's downloaded DLSS models.
inline std::atomic<int (*)(uint32_t, int, void*, HMODULE) noexcept> g_feed_read{nullptr};
inline int __cdecl HookedGetSetting(void* session, void* profile, uint32_t setting_id, void* setting) {
  const int result = g_real_get_setting(session, profile, setting_id, setting);
  if (setting == nullptr) return result;
  if (const auto feed = g_feed_read.load(std::memory_order_acquire); feed != nullptr && !IsWatched(setting_id)) {
    HMODULE caller = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(_ReturnAddress()), &caller);
    return feed(setting_id, result, setting, caller);
  }
  auto* bytes = static_cast<uint8_t*>(setting);
  uint32_t version = 0;
  std::memcpy(&version, bytes, sizeof(version));
  if (version != kSettingVersion1) return result;
  if (!IsWatched(setting_id)) return result;
  uint32_t driver_value = 0;
  bool driver_has = result == kNvapiOk;
  if (driver_has) std::memcpy(&driver_value, bytes + kCurrentValueOffset, sizeof(driver_value));
  else if (result == kNvapiSettingNotFound && g_ceiling_live.load(std::memory_order_relaxed) &&
           (setting_id == kDynamicMaxFrameCount || setting_id == kFgPresetSelection))
    driver_has = GlobalValue(session, setting_id, driver_value);
  const uint32_t preset = g_fg_preset.load(std::memory_order_relaxed);
  if (setting_id == kSrPresetSelection || setting_id == kRrPresetSelection) {
    NgxPreset& ngx = g_ngx_presets[setting_id == kRrPresetSelection];
    const Answer none = DecideNgxPreset(result, driver_value, ngx.chosen.load(std::memory_order_relaxed));
    ngx.taken.store(none.answer, std::memory_order_relaxed);
    ngx.driver.store(driver_value, std::memory_order_release);
    LogRead(setting_id, result, driver_value, none, _ReturnAddress());
    return none.answer ? AnswerDword(bytes, setting_id, result, none.value) : result;
  }
  const Answer answer = Decide(setting_id, result, g_max_multiplier.load(std::memory_order_relaxed), preset,
                               g_sl_override.load(std::memory_order_relaxed),
                               g_ceiling_live.load(std::memory_order_relaxed), driver_value);
  if (result == kNvapiOk && (setting_id == kDlssgMode || setting_id == kDlssgTargetFrameRate)) {
    (setting_id == kDlssgMode ? g_app_mode : g_app_target).store(driver_value, std::memory_order_relaxed);
    static std::atomic_bool told{false};
    if (const uint32_t target = g_app_target.load(); g_app_mode.load() == kDlssgModeDynamic && target != 0 && !told.exchange(true))
      reshade::log::message(reshade::log::level::info,
          ("mfgunlock: the NVIDIA app has Dynamic frame generation on for this game, target " + std::to_string(target) +
           " FPS: NVIDIA's runtime picks the multiplier, and generates nothing while 2x would pass the target.").c_str());
  }
  if (setting_id == kDynamicMaxFrameCount) {
    g_driver_value.store(driver_value, std::memory_order_relaxed);
    g_read_seen.store(true, std::memory_order_release);
  }
  if (setting_id == kFgPresetSelection) {
    NotePresetReader(_ReturnAddress());
    g_fg_preset_startup.store(preset, std::memory_order_relaxed);  // 2.0.0: what this session runs with
    g_fg_preset_answered.store(answer.answer, std::memory_order_relaxed);
    g_fg_preset_driver_found.store(driver_has, std::memory_order_relaxed);
    g_fg_preset_driver.store(driver_value, std::memory_order_relaxed);
    g_fg_preset_read.store(answer.answer ? answer.value : driver_value,
                           std::memory_order_release);
  }
  if (setting_id == kSlDlssOverride) {
    g_sl_override_driver.store(result == kNvapiOk ? driver_value : 0, std::memory_order_relaxed);
    g_sl_override_read.store(answer.answer ? answer.value : (result == kNvapiOk ? driver_value : 0),
                             std::memory_order_release);
  }
  LogRead(setting_id, result, driver_value, answer, _ReturnAddress());
  if (!answer.answer) return result;
  if (setting_id == kDynamicMaxFrameCount) {
    g_ceiling_given.fetch_or(1u << (answer.value & 31), std::memory_order_relaxed);
    g_answered_value.store(answer.value, std::memory_order_relaxed);
    g_ceiling_reads.fetch_add(1, std::memory_order_release);
  }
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
    g_get_global_profile = reinterpret_cast<GetGlobalProfileFn>(query(kGetGlobalProfileId));  // 2.0.0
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
