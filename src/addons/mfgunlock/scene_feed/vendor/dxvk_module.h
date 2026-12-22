#pragma once
// V1.8.1: tells a DXVK runtime from any other DLL of the same name. DXVK takes the place of Direct3D 8, 9, 10 or 11
// (and of DXGI beside the last two) and draws with Vulkan, so a game that runs on it is a Vulkan game to the menu and
// the feed. Its DLLs carry the names of the runtimes they replace, which wrappers, ReShade and OptiScaler use too, so
// the name alone proves nothing: every DXVK build states "DXVK" as its company in its version resource (checked on
// Portal 2's own dxvk_d3d9.dll and on RTX Remix's fork).
//
// Safe under the loader lock: the resource is read from the mapped image (optiscaler_host::ReadVersionString).
#include "optiscaler_host.h"
#include <Windows.h>
#include <cwchar>

namespace dxvk_module
{
// The names DXVK's DLLs are installed under, and the ones a game that ships DXVK itself gives them.
inline bool RuntimeName(const wchar_t* leaf) noexcept
{
    if (!leaf) return false;
    for (const wchar_t* name : {L"d3d8.dll", L"d3d9.dll", L"d3d10core.dll", L"d3d11.dll", L"dxgi.dll"})
        if (!_wcsicmp(leaf, name)) return true;
    return !_wcsnicmp(leaf, L"dxvk_", 5);
}

// `leaf`: the module's file name. Only a DLL under a runtime's name has its version resource read.
inline bool Is(HMODULE module, const wchar_t* leaf) noexcept
{
    if (!module || !RuntimeName(leaf)) return false;
    wchar_t company[16]{};
    return optiscaler_host::ReadVersionString(module, L"CompanyName", company, _countof(company))
        && !_wcsicmp(company, L"DXVK");
}
}
