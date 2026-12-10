// SPDX-License-Identifier: MIT
// 1.12.2 (item 4, stage 3): the standalone's file name, changed from the panel (standalone card).
//
// The standalone is one DLL beside the game's exe, loaded under a proxy name. The panel can move it to
// another of those names or take it out. Rules:
//   - a file of another mod, of ReShade or one this code does not know is never replaced, renamed or
//     deleted; only the standalone's own files are touched (they carry kMarker);
//   - the loaded file cannot be deleted while the game runs, so it is renamed: <name>.mfgunlock-old
//     after a move (the next start, from the new name, deletes it) or <name>.mfgunlock-removed after an
//     uninstall (the game does not load it; the player deletes it, or renames it back);
//   - every step is undone when the next one fails, and Undo puts the previous state back.
// No ImGui here: tests/standalone_install_tests.cpp runs these on a temporary folder.
#pragma once

#include <windows.h>

#include <array>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <string>

namespace mfgunlock::standalone {

inline constexpr int kNameCount = 5;
inline constexpr const wchar_t* kNames[kNameCount] = {L"dxgi.dll", L"d3d12.dll", L"dinput8.dll", L"winmm.dll", L"version.dll"};
// Text only the standalone's file holds (its Vulkan layer's name).
inline constexpr char kMarker[] = "VK_LAYER_mfgunlock_core";
inline constexpr wchar_t kOldSuffix[] = L".mfgunlock-old";
inline constexpr wchar_t kRemovedSuffix[] = L".mfgunlock-removed";
inline constexpr wchar_t kTempSuffix[] = L".mfgunlock-tmp";

// Who holds a name in the game's folder.
enum class Owner { kFree, kThis, kStandalone, kReShade, kOther };
// kInstalled: loaded from `self`. kMoving: moved to `next` for the next start. kRemoving: uninstalled.
enum class Phase { kInstalled, kMoving, kRemoving };

struct Status {
  Phase phase = Phase::kInstalled;
  int current = -1;  // index of self's name in kNames; -1 for another name
  int next = -1;     // kMoving: the name the next start loads
  std::array<Owner, kNameCount> owners{};
  std::string anticheat;  // the anti-cheat found beside the game, or empty
};

enum class Result { kOk, kTaken, kFailed };

// The standalone's core, which MFG Unlock registered with: it exports MFGUnlockCoreVersion.
inline bool IsCoreModule(HMODULE module) {
  return module != nullptr && GetProcAddress(module, "MFGUnlockCoreVersion") != nullptr;
}

inline std::wstring Lower(std::wstring text) {
  for (auto& c : text) c = static_cast<wchar_t>(std::towlower(c));
  return text;
}
inline bool SamePath(const std::filesystem::path& a, const std::filesystem::path& b) {
  return Lower(a.wstring()) == Lower(b.wstring());
}
inline std::filesystem::path WithSuffix(const std::filesystem::path& file, const wchar_t* suffix) {
  return std::filesystem::path(file.wstring() + suffix);
}
inline bool Exists(const std::filesystem::path& file) {
  const DWORD attributes = GetFileAttributesW(file.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Whether the file holds the ASCII text, read through a mapping.
inline bool FileHas(const std::filesystem::path& file, const char* text) {
  const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  bool found = false;
  LARGE_INTEGER size{};
  if (GetFileSizeEx(handle, &size) && size.QuadPart > 0 && size.QuadPart < (512ll << 20)) {
    if (const HANDLE mapping = CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
      if (const auto* data = static_cast<const char*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0))) {
        const size_t length = std::strlen(text), total = static_cast<size_t>(size.QuadPart);
        for (size_t i = 0; !found && length <= total && i <= total - length;) {
          const void* hit = std::memchr(data + i, text[0], total - length + 1 - i);
          if (!hit) break;
          i = static_cast<size_t>(static_cast<const char*>(hit) - data);
          found = std::memcmp(data + i, text, length) == 0;
          ++i;
        }
        UnmapViewOfFile(data);
      }
      CloseHandle(mapping);
    }
  }
  CloseHandle(handle);
  return found;
}
inline bool IsStandalone(const std::filesystem::path& file) { return FileHas(file, kMarker); }

inline Owner Classify(const std::filesystem::path& file, const std::filesystem::path& self) {
  if (!Exists(file)) return Owner::kFree;
  if (SamePath(file, self)) return Owner::kThis;
  if (IsStandalone(file)) return Owner::kStandalone;
  if (FileHas(file, "ReShadeVersion")) return Owner::kReShade;
  return Owner::kOther;
}

inline int NameIndex(const std::filesystem::path& file) {
  const std::wstring name = Lower(file.filename().wstring());
  for (int i = 0; i < kNameCount; ++i)
    if (name == kNames[i]) return i;
  return -1;
}

// An anti-cheat beside the game: its folder or launcher, in the exe's folder or up to two above it.
inline std::string DetectAntiCheat(const std::filesystem::path& folder) {
  std::filesystem::path at = folder;
  for (int level = 0; level < 3 && !at.empty(); ++level, at = at.parent_path()) {
    std::error_code ec;
    if (std::filesystem::is_directory(at / L"EasyAntiCheat", ec) || Exists(at / L"start_protected_game.exe") ||
        Exists(at / L"EasyAntiCheat_EOS_Setup.exe"))
      return "Easy Anti-Cheat";
    if (std::filesystem::is_directory(at / L"BattlEye", ec)) return "BattlEye";
    if (at == at.root_path()) break;
  }
  return {};
}

inline Status Read(const std::filesystem::path& self) {
  Status status;
  const auto folder = self.parent_path();
  status.current = NameIndex(self);
  for (int i = 0; i < kNameCount; ++i) status.owners[i] = Classify(folder / kNames[i], self);
  if (!Exists(self)) {
    if (Exists(WithSuffix(self, kOldSuffix))) {
      status.phase = Phase::kMoving;
      for (int i = 0; i < kNameCount; ++i)
        if (status.owners[i] == Owner::kStandalone) { status.next = i; break; }
    } else if (Exists(WithSuffix(self, kRemovedSuffix))) {
      status.phase = Phase::kRemoving;
    }
  }
  status.anticheat = DetectAntiCheat(folder);
  return status;
}

// A rename that never replaces: MoveFileExW without MOVEFILE_REPLACE_EXISTING.
inline bool Rename(const std::filesystem::path& from, const std::filesystem::path& to) {
  return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
}
// A leftover of the standalone's own (an earlier move or uninstall) may be cleared; nothing else.
inline bool ClearOwnLeftover(const std::filesystem::path& file) {
  if (!Exists(file)) return true;
  return IsStandalone(file) && DeleteFileW(file.c_str()) != FALSE;
}

// The standalone loads as kNames[target] from the next start: a copy there, then the loaded file aside.
inline Result Move(const std::filesystem::path& self, int target, DWORD* error = nullptr) {
  if (target < 0 || target >= kNameCount) return Result::kFailed;
  const auto to = self.parent_path() / kNames[target];
  if (Exists(to)) return Result::kTaken;
  const auto temp = WithSuffix(to, kTempSuffix);
  const auto old = WithSuffix(self, kOldSuffix);
  const auto fail = [&](Result result) {
    if (error) *error = GetLastError();
    return result;
  };
  if (!ClearOwnLeftover(temp) || !ClearOwnLeftover(old)) return fail(Result::kFailed);
  if (!CopyFileW(self.c_str(), temp.c_str(), TRUE)) return fail(Result::kFailed);
  if (!Rename(temp, to)) {
    const Result result = fail(Exists(to) ? Result::kTaken : Result::kFailed);
    DeleteFileW(temp.c_str());
    return result;
  }
  if (!Rename(self, old)) {
    const Result result = fail(Result::kFailed);
    DeleteFileW(to.c_str());  // the copy made just above
    return result;
  }
  return Result::kOk;
}

// Back to `self` after a Move to kNames[next].
inline Result UndoMove(const std::filesystem::path& self, int next, DWORD* error = nullptr) {
  const auto old = WithSuffix(self, kOldSuffix);
  if (!Exists(old) || Exists(self)) return Result::kFailed;
  if (!Rename(old, self)) {
    if (error) *error = GetLastError();
    return Result::kFailed;
  }
  if (next >= 0 && next < kNameCount) {
    const auto copy = self.parent_path() / kNames[next];
    if (IsStandalone(copy)) DeleteFileW(copy.c_str());
  }
  return Result::kOk;
}

inline Result Uninstall(const std::filesystem::path& self, DWORD* error = nullptr) {
  const auto removed = WithSuffix(self, kRemovedSuffix);
  if (!ClearOwnLeftover(removed) || !Rename(self, removed)) {
    if (error) *error = GetLastError();
    return Result::kFailed;
  }
  return Result::kOk;
}

inline Result UndoUninstall(const std::filesystem::path& self, DWORD* error = nullptr) {
  const auto removed = WithSuffix(self, kRemovedSuffix);
  if (!Exists(removed) || Exists(self) || !Rename(removed, self)) {
    if (error) *error = GetLastError();
    return Result::kFailed;
  }
  return Result::kOk;
}

// At start: the file an earlier move set aside (<name>.mfgunlock-old), if it is the standalone's and no
// longer loaded. Returns how many were deleted.
inline int CleanupOld(const std::filesystem::path& folder) {
  int deleted = 0;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
    const auto name = Lower(it->path().filename().wstring());
    const size_t suffix = std::wcslen(kOldSuffix);
    if (name.size() <= suffix || name.compare(name.size() - suffix, suffix, kOldSuffix) != 0) continue;
    if (IsStandalone(it->path()) && DeleteFileW(it->path().c_str())) ++deleted;
  }
  return deleted;
}

}  // namespace mfgunlock::standalone
