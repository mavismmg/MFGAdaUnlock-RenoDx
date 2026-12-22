// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: two parts of the addon want the same entry point (ffxDispatch: the XeMFG FidelityFX adapter and the scene
// feed). MinHook patches a function once, so the second one detours the first one's detour instead.
#include <windows.h>

#include <cstring>

namespace mfgunlock {
// Where a patched entry of another module jumps to, when that is a function of ours; null otherwise.
inline void* OwnDetour(void* entry) noexcept {
  const auto module_of = [](const void* address) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &module);
    return module;
  };
  const HMODULE self = module_of(reinterpret_cast<const void*>(&OwnDetour));
  auto* at = static_cast<unsigned char*>(entry);
  for (int hop = 0; at != nullptr && hop < 4; ++hop) {
    MEMORY_BASIC_INFORMATION memory{};
    constexpr DWORD kReadable = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (VirtualQuery(at, &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT ||
        (memory.Protect & kReadable) == 0 || (memory.Protect & PAGE_GUARD) != 0)
      return nullptr;
    if (hop != 0 && module_of(at) == self) return at;
    if (at[0] == 0xEB) {
      at += 2 + static_cast<signed char>(at[1]);
    } else if (at[0] == 0xE9) {
      int offset = 0;
      std::memcpy(&offset, at + 1, sizeof(offset));
      at += 5 + static_cast<ptrdiff_t>(offset);
    } else if (at[0] == 0xFF && at[1] == 0x25) {
      int offset = 0;
      std::memcpy(&offset, at + 2, sizeof(offset));
      void* next = nullptr;
      std::memcpy(&next, at + 6 + static_cast<ptrdiff_t>(offset), sizeof(next));
      at = static_cast<unsigned char*>(next);
    } else {
      return nullptr;
    }
  }
  return nullptr;
}
}  // namespace mfgunlock
