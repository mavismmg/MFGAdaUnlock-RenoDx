// SPDX-License-Identifier: MIT
// 1.12.2 (item 4, stage 2): the standalone's entry point, built into ReShade's core (BSD-3-Clause, crosire).
//
// The standalone is one DLL, installed under a proxy name (dxgi, d3d12, dinput8, winmm, version...). It
// runs in one of two modes, chosen in DllMain before the core starts:
//   - active: no other ReShade is loaded or installed for this game. The core starts with its own ini and
//     log (MFGUnlock-Core.ini/.log beside the game's exe) and loads the embedded MFG Unlock add-on,
//     unpacked to %LOCALAPPDATA%\MFGUnlock\core\<hash>, then the other add-ons beside this DLL, whose
//     settings are in ReShade's menu (it opens only when there are some). For Vulkan, ReShade's layer
//     is enabled for this process through the loader's environment variables;
//   - dormant: another ReShade is loaded, or installed beside the exe, or as the Vulkan layer for this game.
//     The core never starts, so nothing is hooked twice. Every export forwards to the system DLL of its
//     name, the core's ReShade API is hidden, so add-ons register with the other ReShade, and the embedded
//     add-on is loaded into that ReShade unless an MFG Unlock add-on is already there.
// Never fails the load: a game whose dxgi.dll fails to load does not start.

// ReShade's sources include windows.h with their own definitions; keep this file self-contained.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <shlobj.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "dll_log.hpp"
#include "standalone_exports.hpp"
#include "standalone_resource.h"

BOOL APIENTRY ReShadeCoreDllMain(HMODULE module, DWORD reason, LPVOID reserved);

// The add-on finds out it runs in the standalone by this export of the module it registered with
// (the panel's standalone card, standalone_install.hpp). Never "ReShade...": see hide_exports.py.
extern "C" __declspec(dllexport) const char *MFGUnlockCoreVersion = "1.13.0";
namespace reshade {
std::filesystem::path mfgunlock_embedded_addon_folder();
std::vector<std::filesystem::path> mfgunlock_core_addon_files();
bool mfgunlock_core_menu_enabled();
}

namespace {

constexpr wchar_t kVulkanLayer[] = L"VK_LAYER_mfgunlock_core";

HMODULE g_self = nullptr;
std::atomic<int> g_other_addons{0};
bool g_active = false;
std::wstring g_dormant_reason;
std::filesystem::path g_addon_folder;
void *g_real[4096];  // the core's functions, by export index (GetProcAddress on the hidden ordinals)

std::filesystem::path ModulePath(HMODULE module) {
  std::wstring path(32768, L'\0');
  const DWORD n = GetModuleFileNameW(module, path.data(), DWORD(path.size()));
  if (n == 0 || n >= path.size()) return {};
  path.resize(n);
  return path;
}

std::filesystem::path ExeFolder() { return ModulePath(nullptr).parent_path(); }

bool SamePath(const std::filesystem::path &a, const std::filesystem::path &b) {
  return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

// Another loaded module exporting `name` (ours excluded).
HMODULE LoadedModuleExporting(const char *name, const char *also = nullptr) {
  HMODULE modules[1024];
  DWORD needed = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) return nullptr;
  const DWORD count = (std::min)(DWORD(needed / sizeof(HMODULE)), DWORD(ARRAYSIZE(modules)));
  for (DWORD i = 1; i < count; ++i) {
    if (modules[i] == g_self) continue;
    if (GetProcAddress(modules[i], name) != nullptr && (also == nullptr || GetProcAddress(modules[i], also) != nullptr))
      return modules[i];
  }
  return nullptr;
}

// A file holding the ASCII text (a ReShade build exports "ReShadeVersion" by name).
bool FileContains(const std::filesystem::path &path, const char *text) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  bool found = false;
  LARGE_INTEGER size{};
  if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (256ll << 20)) {
    const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping != nullptr) {
      const auto *data = static_cast<const char *>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
      if (data != nullptr) {
        const size_t length = std::strlen(text), total = size_t(size.QuadPart);
        for (size_t i = 0; !found && i + length <= total; ++i) {
          const void *hit = std::memchr(data + i, text[0], total - length + 1 - i);
          if (hit == nullptr) break;
          i = size_t(static_cast<const char *>(hit) - data);
          found = std::memcmp(data + i, text, length) == 0;
        }
        UnmapViewOfFile(data);
      }
      CloseHandle(mapping);
    }
  }
  CloseHandle(file);
  return found;
}

// The proxy names ReShade is installed under, and ASI loaders' plugin names.
const wchar_t *const kProxyNames[] = {L"dxgi.dll",   L"d3d9.dll",     L"d3d10.dll",   L"d3d11.dll", L"d3d12.dll",
                                      L"dinput8.dll", L"opengl32.dll", L"ddraw.dll",   L"winmm.dll", L"version.dll",
                                      L"ReShade64.dll", L"ReShade64.asi"};

// A ReShade installed beside the exe that is not this file.
std::filesystem::path InstalledReShade() {
  const auto folder = ExeFolder();
  const auto self = ModulePath(g_self);
  for (const wchar_t *name : kProxyNames) {
    const auto path = folder / name;
    if (SamePath(path, self)) continue;
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
    if (FileContains(path, "ReShadeVersion")) return path;
  }
  return {};
}

// ReShade's Vulkan layer, registered in Windows, with a ReShade.ini beside the exe (where it loads). Not a
// reason to stay off: it loads only when the game creates a Vulkan instance, and then stops by itself
// (it finds this core). A ReShade installed as dxgi.dll leaves the same ini, so the two cannot be told
// apart here; the log says what happens.
bool VulkanLayerEnabled() {
  if (GetFileAttributesW((ExeFolder() / L"ReShade.ini").c_str()) == INVALID_FILE_ATTRIBUTES) return false;
  for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers", 0, KEY_READ, &key) != ERROR_SUCCESS) continue;
    bool found = false;
    wchar_t name[1024];
    for (DWORD i = 0;; ++i) {
      DWORD length = ARRAYSIZE(name);
      if (RegEnumValueW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
      std::wstring lower(name, length);
      for (auto &c : lower) c = wchar_t(towlower(c));
      if (lower.find(L"reshade") != std::wstring::npos) { found = true; break; }
    }
    RegCloseKey(key);
    if (found) return true;
  }
  return false;
}

// The core's ReShade API exports leave the build named "ReShadf..." (hide_exports.py): another ReShade
// starting before this DllMain runs must not find them. The active core names them "ReShade..." again,
// in memory, before add-ons look for it; a core that gives up hides them again. The sort order of the
// names, which GetProcAddress searches by halves, is kept: nothing sorts between "ReShade~" and "ReShadf".
void NameReShadeApi(bool visible) {
  auto *base = reinterpret_cast<uint8_t *>(g_self);
  const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
  const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
  const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (dir.VirtualAddress == 0) return;
  const auto *exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(base + dir.VirtualAddress);
  const auto *names = reinterpret_cast<const DWORD *>(base + exports->AddressOfNames);
  for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
    char *name = reinterpret_cast<char *>(base + names[i]);
    if (std::strncmp(name, visible ? "ReShadf" : "ReShade", 7) != 0) continue;
    DWORD old = 0;
    if (VirtualProtect(name + 6, 1, PAGE_READWRITE, &old)) {
      name[6] = visible ? 'e' : 'f';
      VirtualProtect(name + 6, 1, old, &old);
    }
  }
}

std::filesystem::path SystemDll(const char *name) {
  wchar_t folder[MAX_PATH];
  const UINT n = GetSystemDirectoryW(folder, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return {};
  return std::filesystem::path(folder) / std::filesystem::u8path(name);
}

extern "C" intptr_t MissingExport() { return 0; }

void LogLine(const std::string &line) {
  const auto path = ExeFolder() / L"MFGUnlock-Core.log";
  FILE *file = nullptr;
  if (_wfopen_s(&file, path.c_str(), L"a") != 0 || file == nullptr) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  // Several processes of a game (launchers, crash reporters) load the same proxy: name each one.
  std::fprintf(file, "%02u:%02u:%02u:%03u [%5lu] %s | mfgunlock standalone: %s\n", t.wHour, t.wMinute, t.wSecond,
               t.wMilliseconds, GetCurrentProcessId(), ModulePath(nullptr).filename().u8string().c_str(), line.c_str());
  std::fclose(file);
}

std::string Narrow(const std::filesystem::path &path) { return path.u8string(); }

// The embedded add-on, unpacked once per build to %LOCALAPPDATA%\MFGUnlock\core\<hash>. Never beside the
// game: the game's folder is not changed.
std::filesystem::path UnpackAddon() {
  const HRSRC info = FindResourceW(g_self, MAKEINTRESOURCEW(IDR_MFGUNLOCK_ADDON), L"MFGUNLOCK_ADDON");
  const HGLOBAL handle = info ? LoadResource(g_self, info) : nullptr;
  const auto *data = handle ? static_cast<const uint8_t *>(LockResource(handle)) : nullptr;
  const DWORD size = info ? SizeofResource(g_self, info) : 0;
  if (data == nullptr || size == 0) return {};

  uint64_t hash = 1469598103934665603ull;
  for (DWORD i = 0; i < size; ++i) hash = (hash ^ data[i]) * 1099511628211ull;
  wchar_t hex[17];
  swprintf_s(hex, L"%016llx", static_cast<unsigned long long>(hash));

  // 1.13.0: from the environment first, as EnableVulkanLayer does: this also runs in DllMain (LoadEarly), where
  // the shell is not safe to call. The same folder as SHGetKnownFolderPath gives.
  std::filesystem::path root;
  std::wstring environment(32767, L'\0');
  const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", environment.data(), DWORD(environment.size()));
  if (length != 0 && length < environment.size()) {
    environment.resize(length);
    root = environment;
  } else {
    PWSTR local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) root = local;
    CoTaskMemFree(local);
  }
  if (root.empty()) {
    wchar_t temp[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, temp);
    if (n == 0 || n >= MAX_PATH) return {};
    root = temp;
  }
  const auto folder = root / L"MFGUnlock" / L"core" / hex;
  const auto file = folder / L"renodx-mfgunlock.addon64";
  std::error_code ec;
  if (std::filesystem::file_size(file, ec) == size && !ec) return folder;

  std::filesystem::create_directories(folder, ec);
  const auto temp = folder / (std::wstring(L"renodx-mfgunlock.") + std::to_wstring(GetCurrentProcessId()) + L".tmp");
  const HANDLE out = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (out == INVALID_HANDLE_VALUE) return {};
  DWORD written = 0;
  const bool ok = WriteFile(out, data, size, &written, nullptr) && written == size;
  CloseHandle(out);
  // Another game may have unpacked the same build meanwhile; its file is the same.
  if (!ok || (!MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_WRITE_THROUGH) &&
              std::filesystem::file_size(file, ec) != size)) {
    DeleteFileW(temp.c_str());
    return {};
  }
  DeleteFileW(temp.c_str());
  return folder;
}

// An MFG Unlock add-on file the other ReShade will load by itself (beside the exe or beside that ReShade).
std::filesystem::path AddonBesideReShade(HMODULE reshade) {
  for (const auto &folder : {ExeFolder(), ModulePath(reshade).parent_path()}) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
      std::wstring name = it->path().filename().wstring();
      for (auto &c : name) c = wchar_t(towlower(c));
      if (name.find(L"mfgunlock") != std::wstring::npos && it->path().extension() == L".addon64") return it->path();
    }
  }
  return {};
}

// Dormant: waits for the other ReShade (up to two minutes) and loads the embedded add-on into it.
DWORD WINAPI DormantThread(void *) {
  LogLine("dormant, the ReShade core is off (" + Narrow(g_dormant_reason) + "). Exports forward to the system DLLs.");
  for (int i = 0; i < 6000; ++i) {
    const HMODULE reshade = LoadedModuleExporting("ReShadeRegisterAddon", "ReShadeUnregisterAddon");
    if (reshade == nullptr) {
      Sleep(20);
      continue;
    }
    if (LoadedModuleExporting("MFGAXeGetStatus") != nullptr) {
      LogLine("an MFG Unlock add-on is already loaded into " + Narrow(ModulePath(reshade)) + "; nothing to do.");
      return 0;
    }
    if (const auto beside = AddonBesideReShade(reshade); !beside.empty()) {
      LogLine("the other ReShade loads " + Narrow(beside) + " itself; the embedded add-on is not loaded.");
      return 0;
    }
    const auto folder = UnpackAddon();
    if (folder.empty()) {
      LogLine("the embedded add-on could not be unpacked; MFG Unlock does not run.");
      return 0;
    }
    const auto addon = folder / L"renodx-mfgunlock.addon64";
    if (LoadLibraryExW(addon.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
      LogLine("loaded " + Narrow(addon) + " into " + Narrow(ModulePath(reshade)) + ".");
    else
      LogLine("loading " + Narrow(addon) + " failed with error " + std::to_string(GetLastError()) + ".");
    return 0;
  }
  LogLine("no ReShade appeared within two minutes; MFG Unlock does not run in this session.");
  return 0;
}

std::wstring DormantReason() {
  if (const HMODULE other = LoadedModuleExporting("ReShadeVersion"))
    return L"another ReShade is loaded: " + ModulePath(other).wstring();
  if (const auto installed = InstalledReShade(); !installed.empty())
    return L"another ReShade is installed: " + installed.wstring();
  if (GetEnvironmentVariableW(L"MFGUNLOCK_CORE_OFF", nullptr, 0)) return L"MFGUNLOCK_CORE_OFF is set";
  return {};
}

void GoDormant() {
  g_active = false;
  for (unsigned i = 0; i < mfgunlock::core::kExportCount; ++i) mfgunlock_core_slots[i] = mfgr_table[i];
  NameReShadeApi(false);
  if (const HANDLE thread = CreateThread(nullptr, 0, &DormantThread, nullptr, 0, nullptr)) CloseHandle(thread);
}

// Adds `item` to a ';'-separated environment variable of this process, once.
void AppendEnvironment(const wchar_t *name, const std::wstring &item) {
  std::wstring value(32767, L'\0');
  const DWORD n = GetEnvironmentVariableW(name, value.data(), DWORD(value.size()));
  value.resize(n < value.size() ? n : 0);
  if ((L";" + value + L";").find(L";" + item + L";") != std::wstring::npos) return;
  SetEnvironmentVariableW(name, (value.empty() ? item : value + L";" + item).c_str());
}

bool ProcessElevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  TOKEN_ELEVATION elevation{};
  DWORD size = 0;
  const bool elevated = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) && elevation.TokenIsElevated;
  CloseHandle(token);
  return elevated;
}

// Vulkan has no DLL to stand in for: the Vulkan loader calls layers, and ReShade is one. Its layer is
// enabled for this process only, through the loader's environment variables, with a manifest that names
// this DLL (already loaded: the loader gets this same module). Nothing is registered in Windows.
// Child processes the game starts inherit the variables.
void EnableVulkanLayer() {
  if (GetEnvironmentVariableW(L"MFGUNLOCK_CORE_NO_VULKAN", nullptr, 0)) {
    reshade::log::message(reshade::log::level::info, "MFG Unlock core: Vulkan layer off (MFGUNLOCK_CORE_NO_VULKAN is set).");
    return;
  }
  const auto self = ModulePath(g_self);
  std::wstring lower = self.wstring();
  for (auto &c : lower) c = wchar_t(towlower(c));
  uint64_t hash = 1469598103934665603ull;
  for (wchar_t c : lower) hash = (hash ^ uint64_t(c)) * 1099511628211ull;
  wchar_t hex[17];
  swprintf_s(hex, L"%016llx", static_cast<unsigned long long>(hash));

  // Environment, not SHGetKnownFolderPath: this runs in DllMain.
  std::wstring root(32767, L'\0');
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), DWORD(root.size()));
  if (n == 0 || n >= root.size()) n = GetTempPathW(DWORD(root.size()), root.data());
  if (n == 0 || n >= root.size()) return;
  root.resize(n);
  const auto folder = std::filesystem::path(root) / L"MFGUnlock" / L"vulkan" / hex;
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);

  std::string library;
  for (char c : self.u8string()) {
    if (c == '\\' || c == '"') library += '\\';
    library += c;
  }
  const std::string manifest =
      "{\n"
      "\t\"file_format_version\": \"1.0.0\",\n"
      "\t\"layer\": {\n"
      "\t\t\"name\": \"VK_LAYER_mfgunlock_core\",\n"
      "\t\t\"type\": \"GLOBAL\",\n"
      "\t\t\"library_path\": \"" + library + "\",\n"
      "\t\t\"api_version\": \"1.3.268\",\n"
      "\t\t\"implementation_version\": \"1\",\n"
      "\t\t\"description\": \"MFG Unlock standalone (ReShade core by crosire), for this game only\",\n"
      "\t\t\"device_extensions\": [ { \"name\": \"VK_EXT_tooling_info\", \"spec_version\": \"1\", \"entrypoints\": [ \"vkGetPhysicalDeviceToolPropertiesEXT\" ] } ],\n"
      "\t\t\"disable_environment\": { \"DISABLE_VK_LAYER_mfgunlock_core\": \"1\" }\n"
      "\t}\n"
      "}\n";
  const auto file = folder / L"MFGUnlockCore64.json";
  const auto temp = folder / (L"MFGUnlockCore64." + std::to_wstring(GetCurrentProcessId()) + L".tmp");
  const HANDLE out = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (out == INVALID_HANDLE_VALUE) {
    reshade::log::message(reshade::log::level::warning, "MFG Unlock core: the Vulkan layer manifest could not be written to '%s'; Vulkan games are not hooked.", folder.u8string().c_str());
    return;
  }
  DWORD written = 0;
  const bool ok = WriteFile(out, manifest.data(), DWORD(manifest.size()), &written, nullptr) && written == manifest.size();
  CloseHandle(out);
  if (!ok || !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(temp.c_str());
    // Another process of this game may hold the same manifest; it names the same DLL.
    if (!std::filesystem::is_regular_file(file, ec)) return;
  }

  // VK_ADD_LAYER_PATH adds to the loader's search (loader 1.3.234 and later, which drivers install);
  // VK_LAYER_PATH, which older loaders read, would replace it, so it is not set.
  if (VulkanLayerEnabled())
    reshade::log::message(reshade::log::level::warning,
        "MFG Unlock core: ReShade's Vulkan layer is installed in Windows and ReShade.ini is beside the game. If this game uses Vulkan, that ReShade stops (it finds this core) and its effects do not show; remove this DLL to use it.");
  AppendEnvironment(L"VK_ADD_LAYER_PATH", folder.wstring());
  AppendEnvironment(L"VK_INSTANCE_LAYERS", kVulkanLayer);
  reshade::log::message(reshade::log::level::info, "MFG Unlock core: Vulkan layer enabled for this process (manifest '%s').", file.u8string().c_str());
  if (ProcessElevated())
    reshade::log::message(reshade::log::level::warning,
        "MFG Unlock core: the game runs as administrator; the Vulkan loader ignores layer paths from the environment then, so a Vulkan game is not hooked.");
}

// 1.13.0: [MFGUNLOCK] EarlyLoad=1 in the core's ini (MFGUnlock-Core.ini beside the exe), which the add-on
// sets on RTX 20/30: the embedded add-on is loaded here, in DllMain, as ReShade loads its LoadFromDllMain list.
// RTX 20/30 need it in place before the game starts Streamline; loaded at device creation it came after
// Monster Hunter Wilds' slInit, and DLSS Frame Generation stayed locked (RTX 2070, 2026-12-14). ReShade's
// add-on manager finds it registered when it loads add-ons, and skips the file then.
void LoadEarly() {
  const auto ini = ExeFolder() / L"MFGUnlock-Core.ini";
  if (GetPrivateProfileIntW(L"MFGUNLOCK", L"EarlyLoad", 0, ini.c_str()) == 0) return;
  g_addon_folder = UnpackAddon();
  if (g_addon_folder.empty()) {
    reshade::log::message(reshade::log::level::warning, "MFG Unlock core: the embedded add-on could not be unpacked for early loading; it loads at device creation.");
    return;
  }
  const auto addon = g_addon_folder / L"renodx-mfgunlock.addon64";
  reshade::log::message(reshade::log::level::info, "MFG Unlock core: loading the embedded add-on early ([MFGUNLOCK] EarlyLoad=1) ...");
  if (LoadLibraryExW(addon.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) == nullptr)
    reshade::log::message(reshade::log::level::error, "MFG Unlock core: early loading of '%s' failed with error %lu; it loads at device creation.",
                          addon.u8string().c_str(), GetLastError());
}

}  // namespace

// The function behind an export: the core's, or the system DLL's when the core is off or the export is
// only forwarded (winmm, version). Called by the stubs the first time; the slot then points there.
extern "C" void *mfgunlock_core_resolve(unsigned index) {
  if (index >= mfgunlock::core::kExportCount) return reinterpret_cast<void *>(&MissingExport);
  const auto &entry = mfgunlock::core::kExports[index];
  void *target = nullptr;
  if (g_active && g_real[index] != nullptr) {
    target = g_real[index];
  } else if (entry.system_dll[0] != '\0') {
    // By full path: a bare name would find this module when it is installed under that name.
    const auto path = SystemDll(entry.system_dll);
    HMODULE system = path.empty() ? nullptr : GetModuleHandleW(path.c_str());
    if (system == nullptr && !path.empty()) system = LoadLibraryW(path.c_str());
    if (system != nullptr && system != g_self) {
      target = reinterpret_cast<void *>(GetProcAddress(system, entry.name));
      if (target == nullptr && entry.ordinal != 0)
        target = reinterpret_cast<void *>(GetProcAddress(system, MAKEINTRESOURCEA(entry.ordinal)));
    }
  }
  if (target == nullptr) target = reinterpret_cast<void *>(&MissingExport);
  InterlockedExchangePointer(&mfgunlock_core_slots[index], target);
  return target;
}

// The hook manager pairs this module's exports with the system's by name; give it the core's functions
// behind the stubs, which ReShade's call-through lookups are keyed by.
extern "C" void *mfgunlock_core_export(const char *name, void *stub) {
  if (name == nullptr) return stub;
  for (unsigned i = 0; i < mfgunlock::core::kExportCount; ++i) {
    const auto &entry = mfgunlock::core::kExports[i];
    if (std::strcmp(entry.name, name) == 0) return g_real[i] != nullptr ? g_real[i] : stub;
  }
  return stub;
}

// addon_manager.cpp (patched): the only folder the active core loads add-ons from.
std::filesystem::path reshade::mfgunlock_embedded_addon_folder() {
  if (g_addon_folder.empty()) g_addon_folder = UnpackAddon();
  if (g_addon_folder.empty()) {
    LogLine("the embedded add-on could not be unpacked; MFG Unlock does not run.");
    // A folder that does not exist: the core then loads nothing.
    return ExeFolder() / L"MFGUnlock-no-addon";
  }
  return g_addon_folder;
}

// addon_manager.cpp (patched): the add-ons the active core loads. The embedded MFG Unlock first, then the
// other add-ons beside this DLL, where ReShade looks by default (RenoDX mods and others). Another MFG Unlock
// file there is skipped: it would hook the same functions twice.
std::vector<std::filesystem::path> reshade::mfgunlock_core_addon_files() {
  std::vector<std::filesystem::path> files;
  const auto embedded = mfgunlock_embedded_addon_folder() / L"renodx-mfgunlock.addon64";
  std::error_code ec;
  if (std::filesystem::is_regular_file(embedded, ec)) files.push_back(embedded);

  int others = 0;
  const auto folder = ModulePath(g_self).parent_path();
  for (std::filesystem::directory_iterator it(folder, std::filesystem::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    std::wstring name = it->path().filename().wstring();
    for (auto &c : name) c = wchar_t(towlower(c));
    const auto extension = std::filesystem::path(name).extension();
    if (extension != L".addon64" && extension != L".addon") continue;
    if (name.find(L"mfgunlock") != std::wstring::npos) {
      reshade::log::message(reshade::log::level::warning,
          "MFG Unlock core: skipped '%s': MFG Unlock is built into this DLL. Remove that file, or remove this DLL and use ReShade with it.",
          it->path().u8string().c_str());
      continue;
    }
    files.push_back(it->path());
    ++others;
  }
  g_other_addons.store(others);
  if (others > 0)
    reshade::log::message(reshade::log::level::info,
        "MFG Unlock core: %d other add-on(s) beside this DLL; ReShade's menu opens with its key (Home by default) for their settings.",
        others);
  return files;
}

// runtime_gui.cpp (patched): ReShade's menu holds the settings of other add-ons; without them it stays shut.
// (runtime_gui.cpp defines its functions at global scope, so its declaration names the global one.)
bool reshade::mfgunlock_core_menu_enabled() { return g_other_addons.load(std::memory_order_relaxed) > 0; }
bool mfgunlock_core_menu_enabled() { return reshade::mfgunlock_core_menu_enabled(); }

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
  switch (reason) {
    case DLL_PROCESS_ATTACH: {
      g_self = module;
      g_dormant_reason = DormantReason();
      if (!g_dormant_reason.empty()) {
        GoDormant();
        return TRUE;
      }
      g_active = true;
      NameReShadeApi(true);
      for (unsigned i = 0; i < mfgunlock::core::kExportCount && i < ARRAYSIZE(g_real); ++i) {
        const auto &entry = mfgunlock::core::kExports[i];
        if (entry.real != 0) g_real[i] = reinterpret_cast<void *>(GetProcAddress(module, MAKEINTRESOURCEA(entry.real)));
        mfgunlock_core_slots[i] = g_real[i] != nullptr ? g_real[i] : mfgr_table[i];
      }
      if (!ReShadeCoreDllMain(module, reason, reserved)) {
        // The core refused (another ReShade found by its own check): stay loaded, forward everything.
        g_dormant_reason = L"the core found another ReShade";
        GoDormant();
        return TRUE;
      }
      EnableVulkanLayer();
      LoadEarly();
      return TRUE;
    }
    case DLL_PROCESS_DETACH:
      if (g_active) ReShadeCoreDllMain(module, reason, reserved);
      return TRUE;
    default:
      return g_active ? ReShadeCoreDllMain(module, reason, reserved) : TRUE;
  }
}
