// SPDX-License-Identifier: MIT
#pragma once
// 1.12.2 (item 5): where the Streamline files are.
//
// MFG Unlock's own Streamline (Add frame generation, and the sl.dlss_g.dll it lends): until 1.12.1 only
// <exe folder>\MFGUnlock-Streamline. Ports start their game from another folder than their launcher (Lantern
// Engine runs from engine\out), and some users keep the addon elsewhere, so the files are now looked for in:
//   1. [DLSSG] StreamlineFolder in MFGAdaUnlock.ini (absolute, or relative to the exe folder), when set;
//   2. <exe folder>\MFGUnlock-Streamline (as before);
//   3. <the addon's folder>\MFGUnlock-Streamline;
//   4. the same folder one and two levels above the exe folder (a port's launcher folder).
// The first one that has both sl.interposer.dll and sl.dlss_g.dll wins; with none, the exe folder's (2) is
// reported as missing, as before.
//
// The game's own Streamline: the loaded sl.interposer.dll when there is one; before it loads, the exe folder and
// the subfolders games and ports ship it in. Only for the panel: nothing here loads or changes the game's files.
//
// Candidates() and the folder lists are pure (tests/streamline_location_tests.cpp).
#include <windows.h>

#include <cwctype>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace mfgunlock::sllocation {

inline constexpr const wchar_t* kFolderName = L"MFGUnlock-Streamline";

inline std::wstring Trim(std::wstring text) {
  while (!text.empty() && (iswspace(text.back()) || text.back() == L'"')) text.pop_back();
  size_t start = 0;
  while (start < text.size() && (iswspace(text[start]) || text[start] == L'"')) ++start;
  return text.substr(start);
}

// The folders to look in, in order, without repeats (compared case-insensitively).
inline std::vector<std::filesystem::path> Candidates(const std::wstring& override_folder,
                                                     const std::filesystem::path& exe_dir,
                                                     const std::filesystem::path& addon_dir) {
  std::vector<std::filesystem::path> out;
  const auto add = [&](std::filesystem::path p) {
    if (p.empty()) return;
    p = p.lexically_normal();
    std::wstring text = p.wstring();
    while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/')) text.pop_back();
    p = text;
    for (const auto& existing : out)
      if (_wcsicmp(existing.c_str(), p.c_str()) == 0) return;
    out.push_back(p);
  };
  const std::wstring manual = Trim(override_folder);
  if (!manual.empty()) {
    const std::filesystem::path p(manual);
    add(p.is_absolute() || exe_dir.empty() ? p : exe_dir / p);
  }
  if (!exe_dir.empty()) add(exe_dir / kFolderName);
  if (!addon_dir.empty()) add(addon_dir / kFolderName);
  if (!exe_dir.empty() && exe_dir.has_parent_path() && exe_dir.parent_path() != exe_dir) {
    const auto up = exe_dir.parent_path();
    add(up / kFolderName);
    if (up.has_parent_path() && up.parent_path() != up) add(up.parent_path() / kFolderName);
  }
  return out;
}

// The first candidate where `complete` holds (both files there); empty when none.
inline std::filesystem::path FirstComplete(const std::vector<std::filesystem::path>& candidates,
                                           const std::function<bool(const std::filesystem::path&)>& complete) {
  for (const auto& folder : candidates)
    if (complete(folder)) return folder;
  return {};
}

// Subfolders of the exe folder where games and ports ship their Streamline (Lantern Engine: Out; id Tech:
// streamline\production; Unreal: Binaries\Win64 beside a launcher).
inline const std::vector<std::wstring>& GameSubfolders() {
  static const std::vector<std::wstring> kSubfolders = {
      L"",           L"Out",         L"engine\\out",        L"bin\\x64",          L"Binaries\\Win64",
      L"streamline", L"Streamline\\production", L"plugins\\streamline", L"sl", L"x64"};
  return kSubfolders;
}

// --- Runtime (Windows) ---

inline std::filesystem::path ExeDirectory() {
  std::wstring path(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (n == 0 || n >= path.size()) return {};
  path.resize(n);
  return std::filesystem::path(path).parent_path();
}

inline std::filesystem::path AddonDirectory() {
  HMODULE self = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&AddonDirectory), &self))
    return {};
  std::wstring path(32768, L'\0');
  const DWORD n = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
  if (n == 0 || n >= path.size()) return {};
  path.resize(n);
  return std::filesystem::path(path).parent_path();
}

inline std::wstring ConfiguredOverride() {
  const auto exe = ExeDirectory();
  if (exe.empty()) return {};
  wchar_t text[1024]{};
  GetPrivateProfileStringW(L"DLSSG", L"StreamlineFolder", L"", text, static_cast<DWORD>(std::size(text)),
                           (exe / L"MFGAdaUnlock.ini").c_str());
  return text;
}

inline bool HasBothFiles(const std::filesystem::path& folder) {
  std::error_code ec;
  return std::filesystem::is_regular_file(folder / L"sl.interposer.dll", ec) &&
         std::filesystem::is_regular_file(folder / L"sl.dlss_g.dll", ec);
}

struct OurFolder {
  std::filesystem::path folder;      // the folder to use; the exe folder's default when none is complete
  bool found = false;                // both files are there
  bool from_override = false;        // StreamlineFolder chose it
  bool override_incomplete = false;  // StreamlineFolder is set, but lacks the files
  std::vector<std::filesystem::path> searched;
};

// Resolved once per process: the folder is read before the game's slInit and must not move afterwards.
inline const OurFolder& Ours() {
  static const OurFolder resolved = [] {
    OurFolder r;
    const auto exe = ExeDirectory();
    const std::wstring manual = Trim(ConfiguredOverride());
    r.searched = Candidates(manual, exe, AddonDirectory());
    r.folder = FirstComplete(r.searched, HasBothFiles);
    r.found = !r.folder.empty();
    r.from_override = r.found && !manual.empty() && !r.searched.empty() && r.folder == r.searched.front();
    r.override_incomplete = !manual.empty() && !r.from_override;
    if (!r.found) r.folder = exe.empty() ? std::filesystem::path() : exe / kFolderName;
    return r;
  }();
  return resolved;
}

// Whether a module path lies in MFG Unlock's Streamline folder, wherever it was found.
inline bool InOurFolder(const std::wstring& path) {
  const auto& ours = Ours();
  if (!ours.found) return false;
  const std::wstring folder = ours.folder.wstring() + L"\\";
  return path.size() > folder.size() && _wcsnicmp(path.c_str(), folder.c_str(), folder.size()) == 0;
}

// A path shown relative to the exe folder when it is inside it.
inline std::wstring Relative(const std::filesystem::path& path) {
  const auto exe = ExeDirectory();
  const std::wstring p = path.wstring(), e = exe.wstring() + L"\\";
  if (!exe.empty() && p.size() > e.size() && _wcsnicmp(p.c_str(), e.c_str(), e.size()) == 0)
    return p.substr(e.size());
  return p;
}

// The game's sl.interposer.dll: the loaded one, else the first file in the exe folder's usual subfolders (not
// MFG Unlock's own). Empty when none. Reads the disk: call it from the panel, cached there.
inline std::filesystem::path GameInterposer(bool* loaded = nullptr) {
  if (loaded != nullptr) *loaded = false;
  if (const HMODULE module = GetModuleHandleW(L"sl.interposer.dll"); module != nullptr) {
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(module, path, MAX_PATH) != 0 && !InOurFolder(path)) {
      if (loaded != nullptr) *loaded = true;
      return path;
    }
  }
  const auto exe = ExeDirectory();
  if (exe.empty()) return {};
  std::error_code ec;
  for (const auto& sub : GameSubfolders()) {
    const auto candidate = (sub.empty() ? exe : exe / sub) / L"sl.interposer.dll";
    if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
  }
  return {};
}

}  // namespace mfgunlock::sllocation
