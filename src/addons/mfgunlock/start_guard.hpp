// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: a way out when Add frame generation keeps the game from starting.
//
// The option is read as the game starts and turned off in the panel, which a game that stops at its first frame never
// shows: it stopped again at every start (Resident Evil 4). A file beside the game says that its swap chain is being made
// with the generator; it goes once the game has drawn for a moment, or ends by itself. Still there at the next start, that
// start leaves the option out and says so. The setting is kept: the start after it tries again.
#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace mfgunlock::startguard {
constexpr const wchar_t* kName = L"MFGAdaUnlock.starting";
constexpr uint32_t kDrawing = 120;  // presents

namespace internal {
inline std::filesystem::path file;
inline std::atomic_bool armed{false}, passed{false}, left_out{false};
inline std::atomic<uint32_t> presents{0};
inline std::once_flag once;
inline bool Alive(DWORD pid) {
  const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (process == nullptr) return GetLastError() == ERROR_ACCESS_DENIED;
  const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
  CloseHandle(process);
  return alive;
}
}  // namespace internal

// Decided once, by the first who asks; `folder` is the settings file's.
inline bool LeaveOut(const std::filesystem::path& folder) {
  std::call_once(internal::once, [&] {
    internal::file = folder / kName;
    DWORD pid = 0;
    {
      std::ifstream previous(internal::file);
      if (!previous) return;
      previous >> pid;
    }
    if (pid == GetCurrentProcessId() || (pid != 0 && internal::Alive(pid))) return;  // another copy of the addon, or of the game
    std::error_code error;
    std::filesystem::remove(internal::file, error);
    internal::left_out.store(true);
  });
  return internal::left_out.load(std::memory_order_relaxed);
}
inline bool LeftOut() { return internal::left_out.load(std::memory_order_relaxed); }

// Just before the swap chain with the generator is made.
inline void Arm() {
  if (internal::file.empty() || internal::passed.load() || internal::armed.exchange(true)) return;
  std::ofstream(internal::file, std::ios::trunc) << GetCurrentProcessId();
}
inline void Disarm() {
  internal::passed.store(true);
  if (!internal::armed.exchange(false)) return;
  std::error_code error;
  std::filesystem::remove(internal::file, error);
}
inline void OnPresent() {
  if (internal::armed.load(std::memory_order_relaxed) && internal::presents.fetch_add(1, std::memory_order_relaxed) + 1 == kDrawing) Disarm();
}
}  // namespace mfgunlock::startguard
