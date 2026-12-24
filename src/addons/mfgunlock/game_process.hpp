// SPDX-License-Identifier: MIT
#pragma once
// Whose window counts as the game's. The mod runs in the game's process, except in the 64-bit helper of a 32-bit game
// (scene_feed/game32), where the window belongs to the process the helper serves.
#include <windows.h>

#include <atomic>

namespace mfgunlock {
inline std::atomic<DWORD> g_served_process{0};  // the 32-bit game's; 0: this process is the game

inline bool OwnsWindow(HWND window) noexcept {
  DWORD owner = 0;
  GetWindowThreadProcessId(window, &owner);
  return owner != 0 && (owner == GetCurrentProcessId() || owner == g_served_process.load(std::memory_order_relaxed));
}
}  // namespace mfgunlock
