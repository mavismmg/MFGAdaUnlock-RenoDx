// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: another mod's hooks inside MFG Unlock's own copy of sl.dlss_g.dll.
//
// REFramework looks for that file as it loads and hooks a function of its own choosing in it, for games that bring
// Streamline. Its hook waits until REFramework has started; REFramework starts only once the game runs; and with Add frame
// generation the game is inside that very function, making its swap chain. Neither went on: a black window at every start
// (Resident Evil 4). The copy is MFG Unlock's, not the game's, so the original code goes back before the chain is made.
//
// Only functions the plug-in does not export: one it does is hooked by name, by mods that work with it.
#include <windows.h>
#include <psapi.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <vector>

namespace mfgunlock::pluginhooks {
struct Result {
  unsigned restored = 0;
  std::string by;  // file names of the modules hooked into it
};

namespace internal {
inline bool Readable(const void* at, size_t size) {
  MEMORY_BASIC_INFORMATION m{};
  if (VirtualQuery(at, &m, sizeof(m)) == 0 || m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
  return static_cast<const uint8_t*>(at) + size <= static_cast<const uint8_t*>(m.BaseAddress) + m.RegionSize;
}
inline HMODULE ModuleAt(const void* at) {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(at), &module);
  return module;
}
// Where a chain of jumps ends: the hook itself, past the relay near the function.
inline HMODULE Follow(const uint8_t* at) {
  const HMODULE from = ModuleAt(at);
  for (int hop = 0; hop < 6 && Readable(at, 16); ++hop) {
    int32_t near_by = 0;
    if (at[0] == 0xE9) {
      std::memcpy(&near_by, at + 1, 4);
      at += 5 + near_by;
    } else if (at[0] == 0xFF && at[1] == 0x25) {
      std::memcpy(&near_by, at + 2, 4);
      const uint8_t* slot = at + 6 + near_by;
      if (!Readable(slot, 8)) return nullptr;
      std::memcpy(&at, slot, 8);
    } else if (at[0] == 0x48 && at[1] == 0xB8 && at[10] == 0xFF && at[11] == 0xE0) {  // mov rax, target; jmp rax
      std::memcpy(&at, at + 2, 8);
    } else {
      return nullptr;
    }
    const HMODULE module = ModuleAt(at);
    if (module != nullptr && module != from) return module;
  }
  return nullptr;
}
inline std::wstring PathOf(HMODULE module) {
  wchar_t path[2048]{};
  const DWORD length = GetModuleFileNameW(module, path, 2048);
  return length != 0 && length < 2048 ? std::wstring(path, length) : std::wstring();
}
inline bool Theirs(HMODULE module) {
  if (module == nullptr || module == ModuleAt(reinterpret_cast<const void*>(&Theirs))) return false;
  const std::wstring path = PathOf(module);
  wchar_t windows[MAX_PATH]{};
  const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
  if (path.empty() || (length != 0 && _wcsnicmp(path.c_str(), windows, length) == 0)) return false;
  return _wcsnicmp(path.c_str() + path.find_last_of(L"\\/") + 1, L"sl.", 3) != 0;
}
}  // namespace internal

// Not while the plug-in's code runs: before its first swap chain.
inline Result Release(HMODULE plugin) {
  using namespace internal;
  Result result;
  if (plugin == nullptr) return result;
  std::ifstream file(PathOf(plugin).c_str(), std::ios::binary);
  std::vector<uint8_t> disk((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  auto* const base = reinterpret_cast<uint8_t*>(plugin);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  std::set<uint32_t> exported;
  if (const auto& entry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT]; entry.VirtualAddress != 0) {
    const auto* table = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + entry.VirtualAddress);
    const auto* functions = reinterpret_cast<const uint32_t*>(base + table->AddressOfFunctions);
    exported.insert(functions, functions + table->NumberOfFunctions);
  }
  const auto* section = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
    if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
    const size_t size = section->SizeOfRawData < section->Misc.VirtualSize ? section->SizeOfRawData : section->Misc.VirtualSize;
    if (size_t(section->PointerToRawData) + size > disk.size()) continue;
    uint8_t* const live = base + section->VirtualAddress;
    const uint8_t* const kept = disk.data() + section->PointerToRawData;
    for (size_t at = 0; at + 16 < size; ++at) {
      if (live[at] == kept[at]) continue;
      const HMODULE by = exported.count(section->VirtualAddress + uint32_t(at)) != 0 ? nullptr : Follow(live + at);
      // The bytes a hook covers: its jump, and what it filled up to the next whole instruction.
      const size_t jump = live[at] == 0xFF ? 14 : live[at] == 0x48 ? 12 : 5;
      size_t end = at + jump;
      while (end < size && end < at + 32 && live[end] != kept[end]) ++end;
      DWORD protection = 0;
      if (Theirs(by) && VirtualProtect(live + at, end - at, PAGE_EXECUTE_READWRITE, &protection)) {
        std::memcpy(live + at, kept + at, end - at);
        VirtualProtect(live + at, end - at, protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), live + at, end - at);
        ++result.restored;
        const std::wstring path = PathOf(by);
        std::string name;
        for (const wchar_t c : path.substr(path.find_last_of(L"\\/") + 1)) name += c < 128 ? char(c) : '?';
        if (result.by.find(name) == std::string::npos) result.by += (result.by.empty() ? "" : ", ") + name;
      }
      at = end - 1;
    }
  }
  return result;
}
// The plug-in in use, beside the game or from NVIDIA's cache.
inline Result ReleaseAll() {
  Result all;
  HMODULE modules[2048]{};
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return all;
  for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 2048; ++i) {
    const std::wstring path = internal::PathOf(modules[i]);
    const size_t name = path.find_last_of(L"\\/") + 1;
    if (_wcsicmp(path.c_str() + name, L"sl.dlss_g.dll") != 0 && path.find(L"models\\sl_dlss_g") == std::wstring::npos) continue;
    const Result one = Release(modules[i]);
    all.restored += one.restored;
    if (all.by.empty()) all.by = one.by;
  }
  return all;
}
}  // namespace mfgunlock::pluginhooks
