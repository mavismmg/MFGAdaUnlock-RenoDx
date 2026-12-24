// SPDX-License-Identifier: MIT
// 32-bit games: MFGUnlockHelper64.exe, started by MFGUnlock32.dll. It is the 64-bit program MFG Unlock is
// loaded into, as winmm.dll beside it; the work is that module's (serve64.cpp). Not as dxgi.dll: under that name the core
// answers for calls made to itself only, and the bridge calls System32's.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <timeapi.h>
#include <cstdlib>

namespace {
using ServeFn = int (*)(HANDLE map, HANDLE ask, HANDLE answer, HANDLE game);
ServeFn Find() {
  HMODULE modules[1024];
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return nullptr;
  for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < ARRAYSIZE(modules); ++i)
    if (const auto serve = reinterpret_cast<ServeFn>(GetProcAddress(modules[i], "MFGUnlockServe32"))) return serve;
  return nullptr;
}
}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
  if (__argc != 5) return 2;
  HANDLE handles[4];
  for (int i = 0; i < 4; ++i) handles[i] = reinterpret_cast<HANDLE>(uintptr_t(wcstoul(__wargv[i + 1], nullptr, 10)));
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  timeBeginPeriod(1);  // winmm.dll, that is MFG Unlock, is loaded for this import
  // MFG Unlock's core loads the add-on with the first device.
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 4;
  ServeFn serve = Find();
  if (serve == nullptr) {
    const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    ID3D12Device* device = nullptr;
    if (create != nullptr) create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    serve = Find();
    if (device != nullptr) device->Release();
  }
  factory->Release();
  const int code = serve != nullptr ? serve(handles[0], handles[1], handles[2], handles[3]) : 5;
  TerminateProcess(GetCurrentProcess(), UINT(code));  // nothing of the drivers' or Streamline's left to unwind
  return code;
}
