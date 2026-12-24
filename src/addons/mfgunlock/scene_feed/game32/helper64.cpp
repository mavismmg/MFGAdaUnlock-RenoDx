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
using SetupFn = int (*)(char* message, size_t count);
FARPROC Find(const char* name) {
  HMODULE modules[1024];
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return nullptr;
  for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < ARRAYSIZE(modules); ++i)
    if (const FARPROC found = GetProcAddress(modules[i], name)) return found;
  return nullptr;
}
// The panel is this program's, so with frame generation never turned on there is no panel to turn it on in. Written
// only where the player has not said anything yet.
void TurnOnOnce() {
  wchar_t ini[1024]{};
  const DWORD length = GetModuleFileNameW(nullptr, ini, ARRAYSIZE(ini));
  wchar_t* const name = length != 0 && length < ARRAYSIZE(ini) - 32 ? wcsrchr(ini, L'\\') : nullptr;
  if (name == nullptr) return;
  wcscpy_s(name + 1, 24, L"MFGAdaUnlock.ini");
  if (GetPrivateProfileIntW(L"DLSSG", L"AddFrameGeneration", -1, ini) == UINT(-1)) WritePrivateProfileStringW(L"DLSSG", L"AddFrameGeneration", L"1", ini);
}
}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
  // Opened by hand: the installer of NVIDIA's files (MFGUnlockSetup32).
  const bool setup = __argc == 1;
  if (!setup && __argc != 5) return 2;
  HANDLE handles[4]{};
  for (int i = 0; i < 4 && !setup; ++i) handles[i] = reinterpret_cast<HANDLE>(uintptr_t(wcstoul(__wargv[i + 1], nullptr, 10)));
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  TurnOnOnce();
  timeBeginPeriod(1);  // winmm.dll, that is MFG Unlock, is loaded for this import
  // MFG Unlock's core loads the add-on with the first device.
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 4;
  const char* const name = setup ? "MFGUnlockSetup32" : "MFGUnlockServe32";
  FARPROC found = Find(name);
  ID3D12Device* device = nullptr;
  if (found == nullptr) {
    const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    if (create != nullptr) create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    found = Find(name);
    if (device != nullptr && !setup) device->Release();  // the add-on leaves with the last device
  }
  factory->Release();
  int code = 5;
  if (found != nullptr && !setup) code = reinterpret_cast<ServeFn>(found)(handles[0], handles[1], handles[2], handles[3]);
  if (setup) {
    char message[512] = "MFG Unlock could not be loaded: is winmm.dll, the renamed mfgunlock-standalone.dll, in this folder?";
    if (found != nullptr) code = reinterpret_cast<SetupFn>(found)(message, sizeof(message));
    MessageBoxA(nullptr, code == 0 ? "The installer of NVIDIA's Streamline files has opened in its own window.\n\n"
        "1. Answer Yes there.\n2. Then press OK here: the installer finishes once this program is closed.\n\n"
        "This is done once. After it, just start the game." : message, "MFG Unlock for 32-bit games",
        MB_SETFOREGROUND | (code == 0 ? MB_ICONINFORMATION : MB_ICONWARNING));
  }
  TerminateProcess(GetCurrentProcess(), UINT(code));  // nothing of the drivers' or Streamline's left to unwind
  return code;
}
