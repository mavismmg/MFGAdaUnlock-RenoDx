#pragma once
// V1.8.1: NGX's condition for taking a cached DLSS or DLSS-G model, and the answer the SceneFeed DLSS-G seat gives.
//
// The driver cache holds those models only in NVIDIA's override channel (CMS id 3, app_E658700). The NGX core
// (_nvngx.dll 621.24, the one function that picks a feature's model) takes one from there only when the NVIDIA app's
// DLSS override is on for the game: DRS setting 0x10E41E01 (DLSS Super Resolution) or 0x10E41E03 (Frame Generation)
// reads 1 from the executable's profile, or from the base profile when that has none. Off or not set, the file is
// passed over however new it is. A game that ships its own model never needs this; the seat ships none, so DLSS was
// "not supported" and an RTX 30 had no DLSS-G provider on every PC without the override (Abiotic Factor, RTX 3070 Ti).
//
// So while the seat starts its Streamline, NGX's own read of the setting is answered "on" for each model the seat has no
// copy of. NVIDIA's profiles are never written, and no other module's read is touched.
//
// DLSS-G is also answered outside that start, where the seat counts on the cached model: NGX keeps the first model a
// process loads for a feature, and a game with DLSS of its own starts NGX before the seat. Enshrouded (Vulkan, its
// profile at 0 over a global 1, 22 Dec 2026) got the driver's 310.2.1 that way, which has no DLSSG.MultiFrameCountMax,
// and the seat was held at 2x. DLSS is never answered there: it would replace the version the game ships.
#include "dlssg_preset_policy.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace scene_feed::model_override
{
inline constexpr uint32_t kDlssSetting = 0x10E41E01u;
inline constexpr uint32_t kDlssgSetting = 0x10E41E03u;
inline constexpr uint32_t kOn = 1;

// The models to answer for, as bits.
inline constexpr uint32_t kDlss = 1u;
inline constexpr uint32_t kDlssg = 2u;
constexpr uint32_t ModelOf(uint32_t setting) noexcept
{
    return setting == kDlssSetting ? kDlss : setting == kDlssgSetting ? kDlssg : 0u;
}

// Whether a module path names the NGX core, by its file name (the driver's, in the driver store or System32).
constexpr bool NgxCore(std::wstring_view path) noexcept
{
    constexpr std::wstring_view kName = L"_nvngx.dll";
    if (path.size() <= kName.size()) return false;
    const std::wstring_view leaf = path.substr(path.size() - kName.size());
    const wchar_t before = path[path.size() - kName.size() - 1];
    if (before != L'\\' && before != L'/') return false;
    for (size_t i = 0; i < kName.size(); ++i) {
        const wchar_t c = leaf[i] >= L'A' && leaf[i] <= L'Z' ? wchar_t(leaf[i] - L'A' + L'a') : leaf[i];
        if (c != kName[i]) return false;
    }
    return true;
}

// The driver's answer: a value it holds for this setting, or none.
inline bool DriverValue(uint32_t id, int32_t result, const dlssg_preset::Setting& setting, uint32_t& value) noexcept
{
    value = 0;
    if (setting.version != dlssg_preset::kSettingVersion || result != dlssg_preset::kOk || setting.id != id || setting.type != 0)
        return false;
    value = setting.current.dword;
    return true;
}

// Turns the driver's "off" or "not set" into "on" in the caller's buffer, which the caller has found writable. False,
// with nothing changed, when it is on already, for any other result, or for a structure of another version or type.
inline bool AnswerOn(uint32_t id, int32_t result, dlssg_preset::Setting& setting) noexcept
{
    if (!ModelOf(id) || setting.version != dlssg_preset::kSettingVersion) return false;
    uint32_t value = 0;
    if (DriverValue(id, result, setting, value)) {
        if (value == kOn) return false;
    } else if (result == dlssg_preset::kSettingNotFound) {
        std::memset(&setting, 0, sizeof(setting));
        setting.version = dlssg_preset::kSettingVersion;
        setting.id = id;
    } else {
        return false;
    }
    setting.location = 0;   // NVDRS_CURRENT_PROFILE, for this returned value only
    setting.currentPredefined = 0;
    std::memset(&setting.current, 0, sizeof(setting.current));
    setting.current.dword = kOn;
    return true;
}
}
