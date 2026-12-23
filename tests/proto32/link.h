// SPDX-License-Identifier: MIT
// 32-bit prototype, stage 0: what the two processes share. Every member has the same size and place in 32 and 64 bits.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cwchar>
namespace proto32 {
constexpr uint32_t kSlots = 3, kVersion = 1;
enum class Mode : uint32_t { eDirect = 0, eChild = 1, eOverlay = 2 };
struct Textures { uint64_t color, motion, depth; };          // NT handles, valid in the game's process
struct Shared {
  uint32_t version;
  uint32_t mode;
  uint64_t window;                                           // HWNDs are the same number in both
  uint8_t luid[8];
  uint32_t generate;                                         // 0: present the game's frames alone
  // Size: the game asks (askWidth.. then askSerial); the helper answers with new textures (serial).
  uint32_t askWidth, askHeight;
  std::atomic<uint32_t> askSerial, serial;
  uint32_t width, height;
  Textures textures[kSlots];
  uint64_t readyFence, releasedFence;                        // handles in the game's process, made once
  // Frames: the game counts `submitted` up after its submission; the helper counts `done` up once the next may start.
  std::atomic<uint64_t> submitted, done;
  int64_t submittedAt[kSlots];                               // QueryPerformanceCounter, one clock for the machine
  std::atomic<uint32_t> quit, failed;
  char why[128];
};
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);
static_assert(sizeof(Shared) == 320, "the same layout in 32 and 64 bits");
inline void Name(wchar_t (&out)[64], const wchar_t* what, uint32_t game) { swprintf_s(out, L"Local\\mfgunlock-proto32-%u-%ls", game, what); }
}
