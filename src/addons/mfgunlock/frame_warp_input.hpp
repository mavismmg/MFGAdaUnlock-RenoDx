// SPDX-License-Identifier: MIT
#pragma once
// 1.13.0 (Frame Warp): the mouse, as it arrives and as the game reads it.
//
// The warp turns a frame by what the mouse did after the game read it. With Reflex the game reads the mouse once a
// frame, just before it simulates; between then and the frame's present the reports wait in its queue. A reader in
// another process does not see them in time (Windows hands a background reader the mouse late and in lumps), and a
// process has one raw-input target per device. So, as chasmlol's reflex2-framewarp-reshade (MIT) does, the game's
// registration for the mouse is made to point at a window of MFG Unlock's own, on a thread of its own, which gets
// each report the moment it comes, keeps it, and posts it on to the game's window as the WM_INPUT the game would
// have had, under a made-up handle. GetRawInputData is answered for those handles from the kept reports. The game
// reads the same reports in the same order as before, and Frame Warp knows exactly which of them it has read.
//
// Unlike that add-on, the three user32 functions are detoured (ngx_hook.hpp), not patched in the game's import
// table: every module of the process meets the made-up handles through the same answer (overlays, script
// extenders), and a game that reads the mouse through GetRawInputBuffer is given its registration back at once
// (those reads would otherwise come back empty): Frame Warp then has only what the game read, and does not warp.
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include <include/reshade.hpp>

#include "ngx_hook.hpp"

namespace mfgunlock::framewarp::input {

inline uint64_t NowUs() {
  static const int64_t frequency = [] {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return uint64_t(now.QuadPart / frequency) * 1000000ull + uint64_t(now.QuadPart % frequency) * 1000000ull / frequency;
}

enum class Mode : int {
  kNone = 0,      // the game has not registered for the mouse's raw input (yet)
  kTaken = 1,     // reports arrive here first
  kReadOnly = 2,  // only what the game reads is seen (the takeover failed, or the game reads a buffer)
};

namespace internal {
struct Report {
  RAWINPUTHEADER header;
  RAWMOUSE mouse;
  int64_t sum_x, sum_y;  // the relative counts of every report up to and including this one
  uint64_t us;           // when it came
};
inline constexpr uint64_t kRing = 16384;
inline Report g_ring[kRing];
// The newest report (numbered from 1) and the newest the game has read (or will never be given).
inline std::atomic<uint64_t> g_arrived{0}, g_took{0};
// The counts the game has read, from any route (also without the takeover).
inline std::atomic<int64_t> g_read_x{0}, g_read_y{0};
inline std::atomic<uint64_t> g_last_us{0};
inline std::atomic<int> g_mode{static_cast<int>(Mode::kNone)};
inline std::atomic_bool g_started{false}, g_buffer_seen{false};
inline std::atomic<uint64_t> g_passed{0}, g_kept{0};

inline HMODULE g_module = nullptr;
inline HWND g_window = nullptr;
inline DWORD g_thread = 0;
// What the game asked for: its target window (null: the focus), its flags, and the thread that asked.
inline std::atomic<HWND> g_game_target{nullptr};
inline std::atomic<DWORD> g_game_flags{0}, g_game_thread{0};
inline std::atomic<HWND> g_fallback_window{nullptr};  // the swap chain's window

inline constexpr uintptr_t kMadeUp = 0x4D46570000000000ull, kMadeUpMask = 0xFFFFFF0000000000ull;  // "MFW"

using RegisterFn = BOOL(WINAPI*)(PCRAWINPUTDEVICE, UINT, UINT);
using GetDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using GetBufferFn = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
inline RegisterFn g_real_register = nullptr;
inline GetDataFn g_real_get_data = nullptr;
inline GetBufferFn g_real_get_buffer = nullptr;
inline std::atomic_bool g_hooked{false};

inline void Log(reshade::log::level level, const char* text) {
  reshade::log::message(level, (std::string("mfgunlock: Frame Warp: ") + text).c_str());
}
inline void Took(uint64_t report) {
  uint64_t before = g_took.load(std::memory_order_relaxed);
  while (before < report && !g_took.compare_exchange_weak(before, report, std::memory_order_release)) {
  }
}
// Each registration for the mouse in the process, as asked for: a process has one registration per device, so a
// second module's (Cyberpunk 2077, 2026-12-13: flags 0x100 once a second after a menu) took the game's place, and
// the game's own window got no more reports from here. Each one asked for gets them, as it would have.
struct Target {
  HWND hwnd = nullptr;  // null: the focus of `thread`
  DWORD flags = 0, thread = 0;
};
inline constexpr int kTargets = 4;
inline Target g_targets[kTargets];
inline int g_target_count = 0;
inline std::mutex g_targets_lock;
inline void Remember(HWND hwnd, DWORD flags, DWORD thread) {
  std::lock_guard guard(g_targets_lock);
  for (int i = 0; i < g_target_count; ++i)
    if (g_targets[i].hwnd == hwnd && (hwnd != nullptr || g_targets[i].thread == thread)) {
      g_targets[i] = {hwnd, flags, thread};
      return;
    }
  if (g_target_count == kTargets) {
    std::move(g_targets + 1, g_targets + kTargets, g_targets);
    --g_target_count;
  }
  g_targets[g_target_count++] = {hwnd, flags, thread};
}
// Where one registration's WM_INPUT goes: its target, else the focus of the thread that registered, else the swap
// chain's window.
inline HWND WindowOf(const Target& t) {
  if (t.hwnd != nullptr) return IsWindow(t.hwnd) ? t.hwnd : nullptr;
  GUITHREADINFO info{sizeof(info)};
  if (t.thread != 0 && GetGUIThreadInfo(t.thread, &info)) {
    if (info.hwndFocus != nullptr) return info.hwndFocus;
    if (info.hwndActive != nullptr) return info.hwndActive;
  }
  return g_fallback_window.load(std::memory_order_relaxed);
}
inline HWND GameWindow() {
  return WindowOf({g_game_target.load(std::memory_order_relaxed), 0, g_game_thread.load(std::memory_order_relaxed)});
}
inline bool GameInFront() {
  HWND front = GetForegroundWindow();
  DWORD process = 0;
  if (front != nullptr) GetWindowThreadProcessId(front, &process);
  return process == GetCurrentProcessId();
}

inline LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message != WM_INPUT) return DefWindowProcW(window, message, wparam, lparam);
  struct {
    RAWINPUTHEADER header;
    RAWMOUSE mouse;
    BYTE more[64];
  } raw;
  UINT size = sizeof(raw);
  const GetDataFn read = g_real_get_data != nullptr ? g_real_get_data : &GetRawInputData;
  if (read(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == UINT(-1) ||
      raw.header.dwType != RIM_TYPEMOUSE)
    return DefWindowProcW(window, message, wparam, lparam);
  const bool front = GameInFront();
  // Each registration's window, when it would have had the report (another window has the mouse otherwise).
  HWND to[kTargets]{};
  int targets = 0;
  {
    std::lock_guard guard(g_targets_lock);
    for (int i = 0; i < g_target_count; ++i) {
      if (!front && (g_targets[i].flags & RIDEV_INPUTSINK) == 0) continue;
      HWND window = WindowOf(g_targets[i]);
      if (window == nullptr || std::find(to, to + targets, window) != to + targets) continue;
      to[targets++] = window;
    }
  }
  // A report the game would not have had does not turn its picture either.
  const bool passed = targets > 0;
  const uint64_t n = g_arrived.load(std::memory_order_relaxed) + 1;
  const Report& last = g_ring[(n - 1) % kRing];
  Report& one = g_ring[n % kRing];
  const bool relative = passed && (raw.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0;
  one.header = raw.header;
  one.mouse = raw.mouse;
  one.sum_x = last.sum_x + (relative ? raw.mouse.lLastX : 0);
  one.sum_y = last.sum_y + (relative ? raw.mouse.lLastY : 0);
  one.us = NowUs();
  g_arrived.store(n, std::memory_order_release);
  if (relative && (raw.mouse.lLastX != 0 || raw.mouse.lLastY != 0)) g_last_us.store(one.us, std::memory_order_relaxed);
  bool posted = false;
  for (int i = 0; i < targets; ++i)
    posted = PostMessageW(to[i], WM_INPUT, front ? RIM_INPUT : RIM_INPUTSINK, LPARAM(kMadeUp | n)) || posted;
  if (posted) {
    g_passed.fetch_add(1, std::memory_order_relaxed);
  } else {
    Took(n);  // never to be read by the game: not news to it either
    g_kept.fetch_add(1, std::memory_order_relaxed);
  }
  // (The system's own handle is done with; DefWindowProc frees it.)
  return DefWindowProcW(window, message, wparam, lparam);
}

inline DWORD WINAPI Thread(void* ready) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  WNDCLASSW cls{};
  cls.lpfnWndProc = WindowProc;
  cls.hInstance = g_module;
  cls.lpszClassName = L"MFGUnlockFrameWarpMouse";
  RegisterClassW(&cls);
  g_window = CreateWindowExW(0, cls.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_module, nullptr);
  SetEvent(static_cast<HANDLE>(ready));
  if (g_window == nullptr) return 1;
  MSG message;
  while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
  return 0;
}

// The game's registration for the mouse with our window in its place. Not for one that is not plainly the mouse's.
inline bool Ours(RAWINPUTDEVICE& device) {
  const DWORD kind = device.dwFlags & 0x30;
  if (g_window == nullptr || device.usUsagePage != 1 || device.usUsage != 2 || (device.dwFlags & RIDEV_REMOVE) != 0 ||
      kind == RIDEV_EXCLUDE || kind == RIDEV_PAGEONLY)
    return false;
  // Our own window already: a module that reads the registration and puts it back (nvspcap64.dll, NVIDIA's overlay,
  // once a second in Cyberpunk 2077) says nothing about where the game's reports go.
  if (device.hwndTarget == g_window) {
    device.dwFlags = (device.dwFlags & ~DWORD(RIDEV_CAPTUREMOUSE)) | RIDEV_INPUTSINK;
    return true;
  }
  g_game_flags.store(device.dwFlags, std::memory_order_relaxed);
  g_game_target.store(device.hwndTarget, std::memory_order_relaxed);
  g_game_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  Remember(device.hwndTarget, device.dwFlags, GetCurrentThreadId());
  // (Capturing the mouse needs the target to be the game's own window: the game keeps that by its own focus.)
  device.dwFlags = (device.dwFlags & ~DWORD(RIDEV_CAPTUREMOUSE)) | RIDEV_INPUTSINK;
  device.hwndTarget = g_window;
  return true;
}
// The game's own registration again, as it asked for it.
inline void GiveBack(const char* why) {
  if (g_mode.exchange(static_cast<int>(Mode::kReadOnly)) != static_cast<int>(Mode::kTaken)) return;
  RAWINPUTDEVICE device{1, 2, g_game_flags.load(), g_game_target.load()};
  const RegisterFn reg = g_real_register != nullptr ? g_real_register : &RegisterRawInputDevices;
  const BOOL ok = reg(&device, 1, sizeof(device));
  Took(g_arrived.load(std::memory_order_acquire));
  char text[256];
  std::snprintf(text, sizeof(text), "%s: the mouse's raw input is the game's again (%s); Frame Warp sees only what the "
                "game reads and does not warp.", why, ok ? "registered" : "could not register");
  Log(reshade::log::level::warning, text);
}

inline BOOL WINAPI HookedRegister(PCRAWINPUTDEVICE devices, UINT count, UINT size) {
  if (devices == nullptr || size != sizeof(RAWINPUTDEVICE) || count == 0 || count > 64 ||
      g_mode.load(std::memory_order_relaxed) == static_cast<int>(Mode::kReadOnly) || g_window == nullptr)
    return g_real_register(devices, count, size);
  RAWINPUTDEVICE mine[64];
  std::memcpy(mine, devices, count * sizeof(RAWINPUTDEVICE));
  bool taking = false, leaving = false;
  for (UINT i = 0; i < count; ++i) {
    if (mine[i].usUsagePage == 1 && mine[i].usUsage == 2 && (mine[i].dwFlags & RIDEV_REMOVE) != 0) leaving = true;
    else if (Ours(mine[i])) taking = true;
  }
  if (!taking && !leaving) return g_real_register(devices, count, size);
  BOOL done = g_real_register(mine, count, size);
  if (!done && taking) {
    // Not with our window: as the game asked, and Frame Warp reads what it reads.
    done = g_real_register(devices, count, size);
    g_mode.store(static_cast<int>(Mode::kReadOnly));
    char text[160];
    std::snprintf(text, sizeof(text), "the mouse's raw input could not be taken over (error %lu); Frame Warp sees "
                  "only what the game reads.", GetLastError());
    Log(reshade::log::level::warning, text);
    return done;
  }
  if (done) {
    g_mode.store(static_cast<int>(taking ? Mode::kTaken : Mode::kNone));
    static std::atomic<int> said{0};
    if (said.fetch_add(1) < 30) {
      // Who: the window the reports go to (its class, its thread) and the thread that asked.
      HWND target = nullptr;
      for (UINT i = 0; i < count && taking; ++i)
        if (devices[i].usUsagePage == 1 && devices[i].usUsage == 2) target = devices[i].hwndTarget;
      char cls[96] = "none";
      if (target != nullptr) GetClassNameA(target, cls, sizeof(cls));
      HMODULE from = nullptr;
      char module[MAX_PATH] = "?";
      if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(_ReturnAddress()), &from))
        GetModuleFileNameA(from, module, sizeof(module));
      const char* base = std::strrchr(module, '\\');
      char text[480];
      std::snprintf(text, sizeof(text), "%s %s the mouse's raw input (flags 0x%lX, window %p \"%s\", thread %lu)%s",
                    base != nullptr ? base + 1 : module, taking ? "registered for" : "let go of", g_game_flags.load(),
                    static_cast<void*>(target), cls, GetCurrentThreadId(),
                    taking ? "; reports arrive at Frame Warp first, then go to each window registered." : ".");
      Log(reshade::log::level::info, text);
    }
  }
  return done;
}

inline UINT WINAPI HookedGetData(HRAWINPUT input, UINT command, LPVOID data, PUINT size, UINT header_size) {
  if ((reinterpret_cast<uintptr_t>(input) & kMadeUpMask) == kMadeUp) {
    const uint64_t n = reinterpret_cast<uintptr_t>(input) & ~kMadeUpMask, newest = g_arrived.load(std::memory_order_acquire);
    const UINT whole = command == RID_HEADER ? sizeof(RAWINPUTHEADER) : sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
    if (n == 0 || n > newest || newest - n >= kRing - 2 || size == nullptr || header_size != sizeof(RAWINPUTHEADER) ||
        (command != RID_INPUT && command != RID_HEADER)) {
      SetLastError(ERROR_INVALID_HANDLE);
      return UINT(-1);
    }
    if (data == nullptr) {
      *size = whole;
      return 0;
    }
    if (*size < whole) {
      *size = whole;
      SetLastError(ERROR_INSUFFICIENT_BUFFER);
      return UINT(-1);
    }
    const Report& one = g_ring[n % kRing];
    std::memcpy(data, &one, whole);
    // Read: the first RID_INPUT for a report is the game's (another module reading the same message after it, an
    // overlay, finds it read already).
    if (command == RID_INPUT && n > g_took.load(std::memory_order_relaxed)) {
      if ((one.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
        g_read_x.fetch_add(one.mouse.lLastX, std::memory_order_relaxed);
        g_read_y.fetch_add(one.mouse.lLastY, std::memory_order_relaxed);
      }
      Took(n);
    }
    return whole;
  }
  const UINT result = g_real_get_data(input, command, data, size, header_size);
  if (command == RID_INPUT && data != nullptr && result != UINT(-1) && result >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) {
    const auto* raw = static_cast<const RAWINPUT*>(data);
    if (raw->header.dwType == RIM_TYPEMOUSE && (raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 &&
        GetCurrentThreadId() != g_thread) {
      g_read_x.fetch_add(raw->data.mouse.lLastX, std::memory_order_relaxed);
      g_read_y.fetch_add(raw->data.mouse.lLastY, std::memory_order_relaxed);
    }
  }
  return result;
}

inline UINT WINAPI HookedGetBuffer(PRAWINPUT data, PUINT size, UINT header_size) {
  // The made-up handles never reach a buffer: a game that reads one gets its mouse back.
  if (!g_buffer_seen.exchange(true) && g_mode.load() == static_cast<int>(Mode::kTaken))
    GiveBack("the game reads its raw input with GetRawInputBuffer");
  const UINT result = g_real_get_buffer(data, size, header_size);
  if (data != nullptr && result != UINT(-1) && result > 0 && header_size == sizeof(RAWINPUTHEADER)) {
    const auto* at = reinterpret_cast<const BYTE*>(data);
    for (UINT i = 0; i < result; ++i) {
      const auto* raw = reinterpret_cast<const RAWINPUT*>(at);
      if (raw->header.dwType == RIM_TYPEMOUSE && (raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
        g_read_x.fetch_add(raw->data.mouse.lLastX, std::memory_order_relaxed);
        g_read_y.fetch_add(raw->data.mouse.lLastY, std::memory_order_relaxed);
      }
      at += (raw->header.dwSize + sizeof(void*) - 1) & ~(sizeof(void*) - 1);  // NEXTRAWINPUTBLOCK
    }
  }
  return result;
}
}  // namespace internal

// Once, while Frame Warp is wanted: the hooks, the window, and the game's registration if it made one already.
inline void Start(HMODULE module) {
  using namespace internal;
  if (g_started.exchange(true)) return;
  g_module = module;
  const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  const HANDLE thread = ready != nullptr ? CreateThread(nullptr, 0, Thread, ready, 0, &g_thread) : nullptr;
  if (thread == nullptr || WaitForSingleObject(ready, 2000) != WAIT_OBJECT_0 || g_window == nullptr) {
    Log(reshade::log::level::warning, "no window for the mouse; Frame Warp sees only what the game reads.");
    if (ready) CloseHandle(ready);
    return;
  }
  CloseHandle(ready);
  CloseHandle(thread);
  const HMODULE user32 = GetModuleHandleW(L"user32.dll");
  const std::vector<mfgunlock::hook::HookItem> hooks = {
      {"RegisterRawInputDevices", reinterpret_cast<void**>(&g_real_register), reinterpret_cast<void*>(&HookedRegister)},
      {"GetRawInputData", reinterpret_cast<void**>(&g_real_get_data), reinterpret_cast<void*>(&HookedGetData)},
      {"GetRawInputBuffer", reinterpret_cast<void**>(&g_real_get_buffer), reinterpret_cast<void*>(&HookedGetBuffer)}};
  if (!mfgunlock::hook::Install(user32, hooks, "user32.dll")) {
    Log(reshade::log::level::warning, "the raw-input hooks did not go in; Frame Warp does not warp.");
    return;
  }
  g_hooked.store(true);
  // The game may have registered already (Frame Warp turned on in the panel).
  UINT count = 0;
  GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
  RAWINPUTDEVICE devices[64];
  if (count == 0 || count > 64 || GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE)) == UINT(-1)) {
    Log(reshade::log::level::info, "the game has not registered for the mouse's raw input yet; it is taken over when it does.");
    return;
  }
  for (UINT i = 0; i < count; ++i) {
    RAWINPUTDEVICE device = devices[i];
    const DWORD flags = device.dwFlags;
    if (!Ours(device)) continue;
    // (Registered from this thread, not the game's: its focus is looked up through the swap chain's window.)
    g_game_thread.store(0, std::memory_order_relaxed);
    if (g_real_register(&device, 1, sizeof(device))) {
      g_mode.store(static_cast<int>(Mode::kTaken));
      char text[160];
      std::snprintf(text, sizeof(text), "the game's raw input for the mouse (flags 0x%lX) arrives at Frame Warp first now.", flags);
      Log(reshade::log::level::info, text);
    } else {
      g_mode.store(static_cast<int>(Mode::kReadOnly));
      Log(reshade::log::level::warning, "the mouse's raw input could not be taken over; Frame Warp sees only what the game reads.");
    }
    return;
  }
  Log(reshade::log::level::info, "the game has not registered for the mouse's raw input yet; it is taken over when it does.");
}

inline void SetWindow(HWND window) { internal::g_fallback_window.store(window, std::memory_order_relaxed); }
inline Mode CurrentMode() { return static_cast<Mode>(internal::g_mode.load(std::memory_order_relaxed)); }
inline bool Taken() { return CurrentMode() == Mode::kTaken; }

// The counts the game has read so far (both routes).
struct Counts {
  int64_t x = 0, y = 0;
  uint64_t took = 0;  // the newest report it had read (taken mode; 0 otherwise)
};
inline Counts Read() {
  using namespace internal;
  return {g_read_x.load(std::memory_order_relaxed), g_read_y.load(std::memory_order_relaxed),
          g_took.load(std::memory_order_acquire)};
}
// The newest report and the sums at a report (taken mode). False when `n` has left the ring.
inline uint64_t Newest() { return internal::g_arrived.load(std::memory_order_acquire); }
inline bool SumsAt(uint64_t n, int64_t& x, int64_t& y, uint64_t* us = nullptr) {
  using namespace internal;
  const uint64_t newest = Newest();
  if (n > newest || newest - n >= kRing - 2) return false;
  const Report& r = g_ring[n % kRing];
  x = r.sum_x;
  y = r.sum_y;
  if (us) *us = r.us;
  return true;
}
// The newest report that had arrived by `us`, not before `floor`.
inline uint64_t ArrivedBy(uint64_t us, uint64_t floor) {
  using namespace internal;
  uint64_t n = Newest();
  while (n > floor && Newest() - n < kRing - 2 && g_ring[n % kRing].us > us) --n;
  return n;
}
inline uint64_t LastMoveUs() { return internal::g_last_us.load(std::memory_order_relaxed); }
inline uint64_t Passed() { return internal::g_passed.load(std::memory_order_relaxed); }
inline uint64_t Kept() { return internal::g_kept.load(std::memory_order_relaxed); }

}  // namespace mfgunlock::framewarp::input
