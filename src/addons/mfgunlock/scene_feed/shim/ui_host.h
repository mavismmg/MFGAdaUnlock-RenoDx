// SPDX-License-Identifier: MIT
#pragma once
// The scene feed's settings: section [SceneFeed] of MFGAdaUnlock.ini beside the game, like every other setting.
#include <Windows.h>
#include <iterator>
#include <string>
namespace standalone_ui
{
std::wstring SettingsPath(const char*);
// 1, true or on: eOn. 0, false or off: eOff. Anything else: eInvalid. No key: `missing`.
template<class Setting>
Setting ReadOnOff(const wchar_t* section, const wchar_t* key, const wchar_t* path, Setting missing) noexcept
{
    if (!path || !*path) return missing;
    wchar_t value[16]{};
    const DWORD count = GetPrivateProfileStringW(section, key, L"", value, DWORD(std::size(value)), path);
    if (!count) return missing;
    if (count >= std::size(value) - 1) return Setting::eInvalid;
    for (const wchar_t* on : {L"1", L"true", L"on"}) if (!_wcsicmp(value, on)) return Setting::eOn;
    for (const wchar_t* off : {L"0", L"false", L"off"}) if (!_wcsicmp(value, off)) return Setting::eOff;
    return Setting::eInvalid;
}
}
