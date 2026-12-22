// SPDX-License-Identifier: MIT
#pragma once
// The feed answers one question of NGX's: may it take the DLSS models NVIDIA's driver already downloaded
// (scene_feed/model_override_policy.h), for files MFGUnlock-Streamline lacks. The read itself is hooked by
// drs_override.hpp, which hands it to OnDrsRead (feed_host.hpp).
#include "dlssg_preset_policy.h"
#include <Windows.h>
#include <cstdint>
namespace dlssg_preset
{
struct Snapshot { uint32_t failure = 0; };
using SettingFilter = int32_t (*)(uint32_t id, int32_t result, Setting* setting, bool writable, HMODULE caller) noexcept;
bool SetSettingFilter(uint32_t id, SettingFilter filter) noexcept;
inline void SetNvapiFrameGenerationReads(bool) noexcept {}
bool Prepare() noexcept;
inline Snapshot ReadSnapshot(HMODULE) noexcept { return {}; }
}
