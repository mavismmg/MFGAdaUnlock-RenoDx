// SPDX-License-Identifier: MIT
#pragma once
// 1.12.2: the pure part of drs_override.hpp -- which driver profile reads are
// answered, with what, and how an NVDRS_SETTING_V1 is rewritten. No Windows,
// ReShade or hook code here, so tests/drs_setting_tests.cpp can run it.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mfgunlock::drsoverride {
constexpr uint32_t kGetSettingId = 0x73bf8338;            // NvAPI_DRS_GetSetting
constexpr uint32_t kGetGlobalProfileId = 0x617bff9f;      // NvAPI_DRS_GetCurrentGlobalProfile
constexpr uint32_t kDynamicMaxFrameCount = 0x10562D0F;    // max generated frames, Dynamic
constexpr uint32_t kDlssgMode = 0x10308298;
constexpr uint32_t kDlssgMultiFrameCount = 0x104D6667;
constexpr uint32_t kDlssgTargetFrameRate = 0x10CF4125;
// NVAPI's NGX_DLSS_FG_OVERRIDE_RENDER_PRESET_SELECTION_ID: 0 = the provider's
// choice, 1..3 = presets A..C.
constexpr uint32_t kFgPresetSelection = 0x10E41DF1;
// 2.0.0: NVAPI's NGX_DLSS_SR_OVERRIDE_RENDER_PRESET_SELECTION_ID and the Ray Reconstruction one: the NVIDIA app's
// preset for this game (0 = none, 0xFFFFFF = its latest). NVIDIA's model reads each once and it wins over the preset
// the game, or the panel, asks for.
constexpr uint32_t kSrPresetSelection = 0x10E41DF3;
constexpr uint32_t kRrPresetSelection = 0x10E41DF7;
// NVAPI's SL_DLSS_OVERRIDE_ID, the NVIDIA app's Streamline override: 1 makes
// sl.interposer load NVIDIA's downloaded override plugins ("OTA override
// enabled via DRS key", sl_dlss_g_override_0 in Cyberpunk 2077).
constexpr uint32_t kSlDlssOverride = 0x10E41E06;
constexpr int kNvapiOk = 0;
constexpr int kNvapiSettingNotFound = -160;

// NVDRS_SETTING_V1 (nvapi.h R5xx): version 0x13020, 12320 bytes.
constexpr size_t kSettingSize = 12320;
constexpr size_t kSettingIdOffset = 4100;
constexpr size_t kSettingTypeOffset = 4104;
constexpr size_t kSettingLocationOffset = 4108;
constexpr size_t kIsCurrentPredefinedOffset = 4112;
constexpr size_t kCurrentValueOffset = 8220;
constexpr uint32_t kSettingVersion1 = static_cast<uint32_t>(kSettingSize) | (1u << 16);

constexpr bool IsSelectable(uint32_t multiplier) { return multiplier == 0 || (multiplier >= 2 && multiplier <= 6); }
// The setting counts generated frames, as 0x104D6667 does: 1 = 2x ... 5 = 6x.
constexpr uint32_t DrsValueFor(uint32_t multiplier) { return multiplier >= 2 ? multiplier - 1 : 0; }

constexpr bool IsSelectableFgPreset(uint32_t preset) { return preset <= 3; }
constexpr char FgPresetLetter(uint32_t preset) {
  return preset >= 1 && preset <= 26 ? static_cast<char>('A' + preset - 1) : '?';
}

// The reads the hook looks at (logged); the others pass through untouched.
constexpr bool IsWatched(uint32_t setting_id) {
  return setting_id == kDynamicMaxFrameCount || setting_id == kDlssgMode || setting_id == kDlssgMultiFrameCount ||
         setting_id == kDlssgTargetFrameRate || setting_id == kFgPresetSelection || setting_id == kSlDlssOverride ||
         setting_id == kSrPresetSelection || setting_id == kRrPresetSelection;
}

// 2.1.0: the NVIDIA app's Dynamic frame generation (kDlssgMode 4) with a target: NVIDIA's runtime then picks the
// multiplier itself, whatever count was asked for, and generates nothing while 2x would pass the target (Resident Evil 4:
// 70 FPS with a target of 114, so frames came only on dips; The Witcher 3 with the same target: 38 FPS, a steady 3x).
constexpr uint32_t kDlssgModeDynamic = 4;
constexpr bool AppDynamicHolds(uint32_t mode, uint32_t target_fps, double game_fps) {
  return mode == kDlssgModeDynamic && target_fps != 0 && game_fps * 2.0 > static_cast<double>(target_fps);
}

struct Answer {
  bool answer = false;
  uint32_t value = 0;
};
// What to give the caller of GetSetting(setting_id) that returned `result`.
// multiplier: the panel's Dynamic MFG ceiling (0 = Auto); fg_preset: the
// panel's frame generation preset (0 = the game's or driver's); sl_override:
// the Streamline runtime selection's override (0 = untouched, 1 = on for Force
// NVIDIA OTA, 2 = off for Prefer local).
// driver_value: what the driver has for this game (its profile's, else the global one's; 0: nothing).
// ceiling_live (2.0.0): with Auto the ceiling is answered too, with the driver's
// value or 5 (no limit: the most sl.dlss_g generates), so its copy is marked as
// set and a later choice can change it (addon_live_settings.inl).
// The ceiling is answered whatever GetSetting returned (1.8.5, unchanged). The
// preset and the override only over a setting that is there or missing (OK,
// SETTING_NOT_FOUND): any other failure (no session, wrong profile) is left to the caller.
constexpr uint32_t kNoCeiling = 5;
constexpr uint32_t CeilingValue(uint32_t multiplier, uint32_t driver_value) {
  if (multiplier != 0 && IsSelectable(multiplier)) return DrsValueFor(multiplier);
  return driver_value != 0 && driver_value < kNoCeiling ? driver_value : kNoCeiling;
}
constexpr Answer Decide(uint32_t setting_id, int result, uint32_t multiplier, uint32_t fg_preset,
                        uint32_t sl_override = 0, bool ceiling_live = false, uint32_t driver_value = 0) {
  const bool readable = result == kNvapiOk || result == kNvapiSettingNotFound;
  if (setting_id == kDynamicMaxFrameCount && multiplier != 0 && IsSelectable(multiplier))
    return {true, DrsValueFor(multiplier)};
  if (setting_id == kDynamicMaxFrameCount && multiplier == 0 && ceiling_live && readable)
    return {true, CeilingValue(0, driver_value)};
  if (setting_id == kFgPresetSelection && fg_preset != 0 && IsSelectableFgPreset(fg_preset) && readable)
    return {true, fg_preset};
  if (setting_id == kSlDlssOverride && (sl_override == 1 || sl_override == 2) && readable)
    return {true, sl_override == 1 ? 1u : 0u};
  return {};
}

// 2.0.0: with a preset chosen in the panel the model is told that the NVIDIA app has none for this game; the panel's
// then reaches it through the options, also when it changes. Only over an override that is there.
constexpr Answer DecideNgxPreset(int result, uint32_t driver_value, bool chosen) {
  return {result == kNvapiOk && driver_value != 0 && chosen, 0};
}

// Rewrites the NVDRS_SETTING_V1 that GetSetting returned (`result`) to carry
// `value` as the current DWORD of the profile in use. Returns NVAPI_OK, the
// status to give the caller.
inline int AnswerDword(uint8_t* bytes, uint32_t setting_id, int result, uint32_t value) {
  const uint32_t dword_type = 0, current_profile = 0, not_predefined = 0;
  std::memcpy(bytes + kSettingIdOffset, &setting_id, sizeof(setting_id));
  std::memcpy(bytes + kSettingTypeOffset, &dword_type, sizeof(dword_type));
  if (result != kNvapiOk) std::memcpy(bytes + kSettingLocationOffset, &current_profile, sizeof(current_profile));
  std::memcpy(bytes + kIsCurrentPredefinedOffset, &not_predefined, sizeof(not_predefined));
  std::memcpy(bytes + kCurrentValueOffset, &value, sizeof(value));
  return kNvapiOk;
}
}  // namespace mfgunlock::drsoverride
