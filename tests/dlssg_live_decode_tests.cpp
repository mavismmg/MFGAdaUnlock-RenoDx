// SPDX-License-Identifier: MIT
// 1.13.1: the Dynamic MFG ceiling's and the frame generation preset's places in NVIDIA's own files, decoded from
// their code (vendor/dlssg). Each argument is a file; they are mapped, never run. Without arguments, only the
// checks that need no NVIDIA file run.
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "../src/addons/mfgunlock/xemfg/vendor/dlssg/dynamic_max_live.h"
#include "../src/addons/mfgunlock/xemfg/vendor/dlssg/preset_reader.h"

namespace live = dynamic_max_live;
static int failures = 0;
#define EXPECT(condition)                                        \
  do {                                                           \
    if (!(condition)) {                                          \
      std::printf("FAILED line %d: %s\n", __LINE__, #condition); \
      ++failures;                                                \
    }                                                            \
  } while (0)

// A stand-in context behind the plug-in's own global: keys read, the limit set, 5 (the addon's "no limit").
static void CheckWrite(HMODULE image, const live::Layout& layout) {
  auto* context = static_cast<uint8_t*>(
      VirtualAlloc(nullptr, layout.block + 0x100, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  auto* slot = reinterpret_cast<uintptr_t*>(reinterpret_cast<uint8_t*>(image) + layout.slotRva);
  DWORD protection = 0;
  if (context == nullptr || !VirtualProtect(slot, sizeof(*slot), PAGE_WRITECOPY, &protection)) {
    EXPECT(!"the stand-in context goes in");
    return;
  }
  uint8_t* block = context + layout.block;
  const auto value = [&] { uint32_t v = 0; std::memcpy(&v, block + layout.value, sizeof(v)); return v; };
  const auto put = [&](uint32_t v) { std::memcpy(block + layout.value, &v, sizeof(v)); };
  *slot = 0;
  EXPECT(live::Write(image, layout, 1u << 5, 3).failure == live::Failure::eNoContext);
  *slot = reinterpret_cast<uintptr_t>(context);
  put(5);
  EXPECT(live::Write(image, layout, 1u << 5, 3).failure == live::Failure::eNotRead);
  block[layout.latch] = 1;
  EXPECT(live::Write(image, layout, 1u << 5, 3).failure == live::Failure::eNotSet);
  block[layout.value + 4] = 1;
  EXPECT(live::Write(image, layout, 1u << 4, 3).failure == live::Failure::eUnexpected && value() == 5);
  EXPECT(live::Write(image, layout, 1u << 5, 3).failure == live::Failure::eNone && value() == 3);
  EXPECT(live::Write(image, layout, 1u << 3, 0).failure != live::Failure::eNone && value() == 3);
  VirtualFree(context, 0, MEM_RELEASE);
}

int main(int argc, char** argv) {
  EXPECT(live::Decode(GetModuleHandleW(L"kernel32.dll")).failure == live::Failure::eNoKey);
  EXPECT(dlssg_preset::FindCachedReader(GetModuleHandleW(L"kernel32.dll")) == nullptr);
  for (int i = 1; i < argc; ++i) {
    HMODULE image = LoadLibraryExA(argv[i], nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (image == nullptr) {
      std::printf("not mapped (error %lu): %s\n", GetLastError(), argv[i]);
      ++failures;
      continue;
    }
    if (GetProcAddress(image, "slGetPluginFunction") != nullptr) {
      const auto layout = live::Decode(image);
      std::printf("ceiling %-12s slot +0x%X block +0x%X value +0x%X latch +0x%X  %s\n",
                  live::FailureName(layout.failure), layout.slotRva, layout.block, layout.value, layout.latch, argv[i]);
      if (layout) CheckWrite(image, layout);
    } else {
      void* reader = dlssg_preset::FindCachedReader(image);
      const auto layout = dlssg_preset::config::Discover(image, reader);
      const auto rva = [&](uintptr_t p) { return p ? static_cast<unsigned>(p - reinterpret_cast<uintptr_t>(image)) : 0u; };
      std::printf("preset reader +0x%X slot +0x%X create +0x%X evaluate +0x%X  %s\n", rva(reinterpret_cast<uintptr_t>(reader)),
                  rva(reinterpret_cast<uintptr_t>(layout.slot)), rva(layout.create.begin), rva(layout.evaluate.begin), argv[i]);
    }
    FreeLibrary(image);
  }
  std::printf(failures ? "%d failure(s)\n" : "dlssg_live_decode: ok\n", failures);
  return failures ? 1 : 0;
}
