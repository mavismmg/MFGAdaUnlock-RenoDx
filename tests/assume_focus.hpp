// SPDX-License-Identifier: MIT
#pragma once
// --assume-focus (ngx_sr_app, ngx_sr_vk_app): DLSS-G asks GetForegroundWindow and stops while the window is not
// focused. A machine with nobody at it (or a locked one) focuses nothing, so in this process alone the answer is
// the app's window.
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace assume_focus {
inline HWND window = nullptr;
inline HWND WINAPI Own() { return window; }
inline bool Install(HWND own) {
  window = own;
#ifndef _WIN64
  return false;  // the jump below is 64-bit code
#endif
  auto* target = reinterpret_cast<unsigned char*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetForegroundWindow"));
  DWORD old = 0;
  if (!target || !VirtualProtect(target, 12, PAGE_EXECUTE_READWRITE, &old)) return false;
  const auto to = reinterpret_cast<uintptr_t>(&Own);
  target[0] = 0x48, target[1] = 0xb8;  // mov rax, Own; jmp rax
  std::memcpy(target + 2, &to, sizeof(to));
  target[10] = 0xff, target[11] = 0xe0;
  VirtualProtect(target, 12, old, &old);
  FlushInstructionCache(GetCurrentProcess(), target, 12);
  return true;
}
}  // namespace assume_focus
