// SPDX-License-Identifier: MIT
#pragma once
// MFG Unlock is never an OptiScaler plugin: that route of the scene feed always answers "no".
#include <Windows.h>
#include <string>
namespace optiscaler_host
{
enum class Route : unsigned { None = 0, Proxy = 1, Plugin = 2, Late = 3 };
// OptiScaler in the process: it owns the game's inputs and swap chain, so the feed stays out.
bool Detected() noexcept;
inline Route CurrentRoute() noexcept { return Route::None; }
inline bool PluginFgInputSelected(const wchar_t*) noexcept { return false; }
inline std::wstring ReadFrameGenSetting(const wchar_t*) noexcept { return {}; }
// One string of a loaded module's version resource, read from the mapped image. False: none.
bool ReadVersionString(HMODULE module, const wchar_t* name, wchar_t* text, size_t count) noexcept;
}
