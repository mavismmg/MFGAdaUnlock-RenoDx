// SPDX-License-Identifier: MIT
#pragma once
#include <Windows.h>
#include <string>
namespace mod_folder
{
inline std::wstring Directory()
{
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!n || n >= path.size()) return {};
    path.resize(n);
    const size_t end = path.find_last_of(L"\\/");
    return end == std::wstring::npos ? std::wstring{} : path.substr(0, end + 1);
}
}
