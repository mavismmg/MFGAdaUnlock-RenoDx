// SPDX-License-Identifier: MIT
// 32-bit games: MFGUnlock32.dll, the part of MFG Unlock a 32-bit game loads. It answers the Vulkan loader for the game
// (feed_vulkan.cpp) once Start was called, before the game makes its Vulkan instance.
#include "../feed_host.hpp"
#include "live32.h"
#include "single_module.h"

#include <MinHook.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

namespace {
HMODULE g_self = nullptr;
mfgunlock::scenefeed::Callbacks g_callbacks;
PFN_vkCreateInstance g_create_instance = nullptr;
PFN_vkGetInstanceProcAddr g_loader = nullptr;

// ReShade's create_device event, which raises the version in a 64-bit game, has no part here.
VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* instance) {
  const uint32_t asked = info != nullptr && info->pApplicationInfo != nullptr && info->pApplicationInfo->apiVersion != 0
                             ? info->pApplicationInfo->apiVersion
                             : VK_API_VERSION_1_0;
  uint32_t version = VK_API_VERSION_MAJOR(asked) << 12 | VK_API_VERSION_MINOR(asked) << 8;
  if (!mfgunlock::scenefeed::BeginVulkan(version)) return g_create_instance(info, allocator, instance);
  scene_feed::vulkan_front::InstanceEdit edit;
  return g_create_instance(scene_feed::vulkan_front::PrepareInstance(info, g_loader, edit), allocator, instance);
}
}  // namespace

namespace single_module {
HMODULE Self() noexcept { return g_self; }
HMODULE LoadSystemModule(const wchar_t* basename) noexcept { return LoadLibraryExW(basename, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); }
void Log(const wchar_t* text) noexcept {
  static std::mutex lock;
  static FILE* const file = [] {
    wchar_t path[2048]{};
    const DWORD length = GetModuleFileNameW(g_self, path, DWORD(std::size(path)));
    std::wstring name(path, length < std::size(path) ? length : 0);
    name.resize(name.find_last_of(L"\\/") + 1);
    return _wfsopen((name + L"MFGUnlock32.log").c_str(), L"w, ccs=UTF-8", _SH_DENYWR);
  }();
  if (file == nullptr || text == nullptr) return;
  std::lock_guard guard(lock);
  static const ULONGLONG first = GetTickCount64();
  std::fwprintf(file, L"%8.3f %ls\n", double(GetTickCount64() - first) / 1000, text);
  std::fflush(file);
}
}  // namespace single_module
const mfgunlock::scenefeed::Callbacks& mfgunlock::scenefeed::callbacks() noexcept { return g_callbacks; }

// Before the game's first Vulkan call, and not from DllMain. 0: nothing was changed.
extern "C" __declspec(dllexport) int WINAPI MFGUnlock32Start() {
  static const bool started = [] {
    g_callbacks.wanted = [] { return true; };
    const HMODULE loader = single_module::LoadSystemModule(L"vulkan-1.dll");
    if (loader == nullptr) return false;
    g_loader = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
    void* const create = reinterpret_cast<void*>(GetProcAddress(loader, "vkCreateInstance"));
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&CreateInstance), &pinned);
    return g_loader != nullptr && create != nullptr && MH_Initialize() == MH_OK &&
           MH_CreateHook(create, reinterpret_cast<void*>(&CreateInstance), reinterpret_cast<void**>(&g_create_instance)) == MH_OK &&
           MH_EnableHook(create) == MH_OK;
  }();
  single_module::Log(started ? L"MFG Unlock for 32-bit games is on" : L"MFG Unlock for 32-bit games could not start");
  return started;
}
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_self = module;
    DisableThreadLibraryCalls(module);
  }
  return TRUE;
}
