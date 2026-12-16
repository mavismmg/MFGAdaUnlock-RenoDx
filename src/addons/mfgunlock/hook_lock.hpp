// SPDX-License-Identifier: MIT
#pragma once
// 1.10.0: one lock for every code patch in the process. The XMX hooks (Detours, ngx_hook.hpp) and the
// XeMFG/Vulkan hooks (MinHook, xemfg/native_bridge.cpp) both suspend the other threads while they patch; at
// DOOM: The Dark Ages' first Present both ran at once, each suspended the other, and the game hung on a black screen.
#include <windows.h>
#include <tlhelp32.h>
#include <mutex>
#include <vector>

namespace mfgunlock {
inline std::mutex& HookTransactionLock() {
  static std::mutex lock;
  return lock;
}
// The process heap's lock for the whole patch. Both libraries suspend the other threads and then allocate (Detours'
// DetourUpdateThread does); a thread suspended while it held the heap's lock hung DOOM: The Dark Ages at its first
// Present.
// 1.13.1: the lock is no longer taken while the other threads still run. Silver Palace's anti-cheat hooks
// SuspendThread with its own lock, which its exception handler holds while it allocates: the patching thread held
// the heap and waited for that lock inside SuspendThread, the handler held that lock and waited for the heap, and the
// game hung at its first sl.interposer.dll hook. Now every other thread is frozen first, with no lock held; a probe
// thread then checks, with a timeout, that the heap's lock and SuspendThread are both free. A frozen thread holding
// either fails the probe; everything is thawed and tried again. `locked` is false when it never passed: do not patch.
class ProcessHeapGuard {
 public:
  HANDLE heap = GetProcessHeap();
  bool locked = false;

  explicit ProcessHeapGuard(int attempts = 20, DWORD probe_ms = 100) {
    if (heap == nullptr || !StartProbe()) return;
    for (int attempt = 0; attempt < attempts && !locked; ++attempt) {
      Freeze();
      ResetEvent(done_);
      SetEvent(go_);
      if (WaitForSingleObject(done_, probe_ms) == WAIT_OBJECT_0) {
        locked = HeapLock(heap) != FALSE;  // Free: the probe just released it, and nothing else runs.
        if (!locked) Thaw();
      } else {
        Thaw();
        // The probe finishes once the holder runs; until then it must not be asked again.
        if (WaitForSingleObject(done_, 2000) != WAIT_OBJECT_0) break;
        Sleep(static_cast<DWORD>(attempt + 1));
      }
    }
  }
  ~ProcessHeapGuard() {
    if (locked) HeapUnlock(heap);
    Thaw();
    StopProbe();
  }
  ProcessHeapGuard(const ProcessHeapGuard&) = delete;
  ProcessHeapGuard& operator=(const ProcessHeapGuard&) = delete;

 private:
  HANDLE self_ = nullptr, probe_ = nullptr, go_ = nullptr, done_ = nullptr;
  DWORD probe_id_ = 0;
  volatile LONG stop_ = 0;
  std::vector<HANDLE> frozen_;

  static DWORD WINAPI Probe(void* context) {
    auto& guard = *static_cast<ProcessHeapGuard*>(context);
    while (WaitForSingleObject(guard.go_, INFINITE) == WAIT_OBJECT_0 && !guard.stop_) {
      HeapLock(guard.heap);
      HeapUnlock(guard.heap);
      if (SuspendThread(guard.self_) != static_cast<DWORD>(-1)) ResumeThread(guard.self_);
      SetEvent(guard.done_);
    }
    return 0;
  }
  bool StartProbe() {
    go_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    done_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!go_ || !done_ || !DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self_,
                                           THREAD_SUSPEND_RESUME, FALSE, 0)) return false;
    probe_ = CreateThread(nullptr, 64 * 1024, &Probe, this, STACK_SIZE_PARAM_IS_A_RESERVATION, &probe_id_);
    return probe_ != nullptr;
  }
  void StopProbe() {
    if (probe_) {
      stop_ = 1;
      SetEvent(go_);
      WaitForSingleObject(probe_, 2000);
      CloseHandle(probe_);
    }
    for (HANDLE h : {self_, go_, done_}) if (h) CloseHandle(h);
  }
  // Allocates only before the first suspension; Thaw frees nothing either (clear keeps the capacity).
  void Freeze() {
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
      THREADENTRY32 entry{};
      entry.dwSize = sizeof(entry);
      for (BOOL found = Thread32First(snap, &entry); found; found = Thread32Next(snap, &entry)) {
        if (entry.th32OwnerProcessID == pid && entry.th32ThreadID != self && entry.th32ThreadID != probe_id_) {
          if (HANDLE h = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID)) frozen_.push_back(h);
        }
        entry.dwSize = sizeof(entry);
      }
      CloseHandle(snap);
    }
    size_t kept = 0;
    for (HANDLE h : frozen_) {
      if (SuspendThread(h) != static_cast<DWORD>(-1)) frozen_[kept++] = h;
      else CloseHandle(h);
    }
    frozen_.resize(kept);  // Shrinking never reallocates.
  }
  void Thaw() {
    for (HANDLE h : frozen_) {
      ResumeThread(h);
      CloseHandle(h);
    }
    frozen_.clear();
  }
};
}  // namespace mfgunlock
