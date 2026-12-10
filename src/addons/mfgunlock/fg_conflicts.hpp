// SPDX-License-Identifier: MIT
#pragma once
// 1.12.2 (item 5): other mods in the game that can put frame generation of their own in front of the game's
// or MFG Unlock's (OptiScaler's, dlssg-to-fsr3's FSR frame generation in place of DLSS-G, ...). When one is
// loaded and DLSS-G shows no frames, the known way out is to turn frame generation off in the game and in
// that mod, and let MFG Unlock add DLSS-G with its own Streamline (Add frame generation).
//
// Classify() is pure (tests/fg_conflicts_tests.cpp); Scan() walks the loaded modules. Only modules whose
// file name says so, or proxy DLLs and .asi plugins whose version resource names a known mod, are listed:
// a proxy DLL's file name says nothing about what it is.
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

#pragma comment(lib, "version.lib")

namespace mfgunlock::fgconflicts {

enum class Mod { kNone, kOptiScaler, kDlssgToFsr3, kDlssEnabler, kUniscaler };

inline const char* Name(Mod mod) {
  switch (mod) {
    case Mod::kOptiScaler: return "OptiScaler";
    case Mod::kDlssgToFsr3: return "dlssg-to-fsr3";
    case Mod::kDlssEnabler: return "DLSS Enabler";
    case Mod::kUniscaler: return "Uniscaler";
    default: return "";
  }
}

inline std::wstring Lower(std::wstring text) {
  for (auto& c : text) c = static_cast<wchar_t>(towlower(c));
  return text;
}

// A file name that proxies a system or NVIDIA DLL, which mods load as; its version resource says what it is.
inline bool IsProxyName(const std::wstring& file_lower) {
  static const wchar_t* const kProxies[] = {
      L"dxgi.dll",    L"d3d12.dll",   L"d3d11.dll",   L"winmm.dll", L"version.dll", L"dinput8.dll",
      L"wininet.dll", L"winhttp.dll", L"dbghelp.dll", L"nvngx.dll", L"_nvngx.dll",  L"nvngx_dlss.dll"};
  for (const wchar_t* proxy : kProxies)
    if (file_lower == proxy) return true;
  return file_lower.size() > 4 && file_lower.compare(file_lower.size() - 4, 4, L".asi") == 0;
}

// file: the module's file name (no folder). product: its version resource's ProductName and FileDescription
// joined (empty when it has none).
inline Mod Classify(const std::wstring& file, const std::wstring& product) {
  const std::wstring f = Lower(file), p = Lower(product);
  const auto has = [](const std::wstring& text, const wchar_t* needle) { return text.find(needle) != std::wstring::npos; };
  // Distinctive file names, whatever folder or resource.
  if (has(f, L"optiscaler")) return Mod::kOptiScaler;
  if (has(f, L"dlssg_to_fsr3") || has(f, L"dlssg-to-fsr3")) return Mod::kDlssgToFsr3;
  if (has(f, L"dlss-enabler") || has(f, L"dlss_enabler")) return Mod::kDlssEnabler;
  if (has(f, L"uniscaler")) return Mod::kUniscaler;
  // A proxy's resource: a system file of that name has Microsoft's or NVIDIA's.
  if (!IsProxyName(f) || p.empty()) return Mod::kNone;
  if (has(p, L"optiscaler")) return Mod::kOptiScaler;
  if (has(p, L"dlssg-to-fsr3") || has(p, L"dlssg_to_fsr3")) return Mod::kDlssgToFsr3;
  if (has(p, L"dlss enabler") || has(p, L"dlss-enabler")) return Mod::kDlssEnabler;
  if (has(p, L"uniscaler")) return Mod::kUniscaler;
  return Mod::kNone;
}

struct Found {
  Mod mod = Mod::kNone;
  std::wstring file;  // the module's file name
};

// ProductName and FileDescription of a file's version resource (first language), joined by a space.
inline std::wstring ProductText(const wchar_t* path) {
  DWORD handle = 0;
  const DWORD size = GetFileVersionInfoSizeW(path, &handle);
  if (size == 0 || size > (4u << 20)) return {};
  std::vector<unsigned char> data(size);
  if (!GetFileVersionInfoW(path, 0, size, data.data())) return {};
  struct Translation { WORD language, codepage; };
  Translation* translations = nullptr;
  UINT bytes = 0;
  if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translations), &bytes) ||
      bytes < sizeof(Translation))
    return {};
  std::wstring out;
  for (const wchar_t* field : {L"ProductName", L"FileDescription"}) {
    wchar_t query[96];
    swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%s", translations[0].language, translations[0].codepage, field);
    wchar_t* value = nullptr;
    UINT length = 0;
    if (VerQueryValueW(data.data(), query, reinterpret_cast<void**>(&value), &length) && value != nullptr && length > 0) {
      if (!out.empty()) out += L' ';
      out.append(value, wcsnlen(value, length));
    }
  }
  return out;
}

// The loaded modules that are known frame generation mods, one entry per mod. Reads version resources of
// proxy-named modules only, from disk: call it from the panel (cached there), never per frame.
inline std::vector<Found> Scan() {
  std::vector<Found> found;
  HMODULE modules[1024];
  DWORD needed = 0;
  if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) return found;
  const size_t count = (std::min)(static_cast<size_t>(needed / sizeof(HMODULE)), std::size(modules));
  for (size_t i = 0; i < count; ++i) {
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(modules[i], path, MAX_PATH) == 0) continue;
    const wchar_t* slash = wcsrchr(path, L'\\');
    const std::wstring file = slash ? slash + 1 : path;
    Mod mod = Classify(file, L"");
    if (mod == Mod::kNone && IsProxyName(Lower(file))) mod = Classify(file, ProductText(path));
    if (mod == Mod::kNone) continue;
    if (std::none_of(found.begin(), found.end(), [&](const Found& f) { return f.mod == mod; }))
      found.push_back({mod, file});
  }
  return found;
}

}  // namespace mfgunlock::fgconflicts
