// SPDX-License-Identifier: MIT
// What REFramework does to a sl.dlss_g.dll it sees loading (scene_feed_app_tests.py, the -mod cases): it hooks the function
// that names itself linkSwapchainToCmdQueue, and the hook waits until the mod has started, which takes a running game.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

#include <detours.h>

namespace {
struct Name { USHORT length, capacity; PWSTR text; };
struct Loaded { ULONG flags; const Name* path; const Name* file; PVOID base; ULONG size; };
using Notify = void(CALLBACK*)(ULONG, const Loaded*, void*);
using Register = LONG(NTAPI*)(ULONG, Notify, void*, void**);
using Any = void*(__fastcall*)(void*, void*, void*, void*);
Any g_real[2]{};
HANDLE g_running = nullptr;

template <int Copy>
void* __fastcall Hook(void* a, void* b, void* c, void* d) {
  WaitForSingleObject(g_running, INFINITE);
  return g_real[Copy](a, b, c, d);
}
void* Find(uint8_t* base) {
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const size_t size = nt->OptionalHeader.SizeOfImage;
  const auto* text = IMAGE_FIRST_SECTION(nt);
  constexpr char kName[] = "linkSwapchainToCmdQueue";
  for (size_t at = text->VirtualAddress + text->Misc.VirtualSize; at + sizeof(kName) < size; ++at) {
    if (std::memcmp(base + at, kName, sizeof(kName)) != 0) continue;
    for (size_t code = text->VirtualAddress; code + 7 < text->VirtualAddress + text->Misc.VirtualSize; ++code) {
      int32_t distance = 0;
      std::memcpy(&distance, base + code + 3, 4);
      if ((base[code] != 0x48 && base[code] != 0x4C) || base[code + 1] != 0x8D || code + 7 + distance != at) continue;
      DWORD64 image = 0;
      auto* function = RtlLookupFunctionEntry(DWORD64(base + code), &image, nullptr);
      while (function != nullptr) {  // a part of a function that was split: its first part
        const auto* unwind = base + function->UnwindData;
        if ((unwind[0] >> 3 & UNW_FLAG_CHAININFO) == 0) return base + function->BeginAddress;
        function = reinterpret_cast<RUNTIME_FUNCTION*>(const_cast<uint8_t*>(unwind) + 4 + ((unwind[2] + 1) & ~1) * 2);
      }
    }
  }
  return nullptr;
}
void CALLBACK OnModule(ULONG reason, const Loaded* data, void*) {
  if (reason != 1) return;
  // REFramework knows the first name only; the plug-in in NVIDIA's cache is taken too, which this PC may prefer.
  const std::wstring path(data->path->text, data->path->length / 2);
  const int copy = path.find(L"sl_dlss_g") != std::wstring::npos ? 1 : 0;
  if (copy == 0 && path.find(L"sl.dlss_g.dll") == std::wstring::npos) return;
  g_real[copy] = reinterpret_cast<Any>(Find(static_cast<uint8_t*>(data->base)));  // each time it is loaded anew
  if (g_real[copy] == nullptr) {
    std::puts("stuck_mod: function not found");
    return;
  }
  DetourTransactionBegin();
  DetourUpdateThread(GetCurrentThread());
  DetourAttach(reinterpret_cast<void**>(&g_real[copy]), copy == 0 ? reinterpret_cast<void*>(&Hook<0>) : reinterpret_cast<void*>(&Hook<1>));
  std::printf("stuck_mod: hooked copy %d: %ld\n", copy, DetourTransactionCommit());
  std::fflush(stdout);
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, void*) {
  if (reason != DLL_PROCESS_ATTACH) return TRUE;
  g_running = CreateEventW(nullptr, TRUE, FALSE, (L"scene_app_running_" + std::to_wstring(GetCurrentProcessId())).c_str());
  void* cookie = nullptr;
  if (const auto add = reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification")))
    add(0, &OnModule, nullptr, &cookie);
  return TRUE;
}
