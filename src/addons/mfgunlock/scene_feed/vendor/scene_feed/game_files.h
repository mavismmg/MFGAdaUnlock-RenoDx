#pragma once
// strayfg.1: what the files beside a game say about frame generation of its own, which keeps the scene feed out (live.cpp).
//
// A game with DLSS Frame Generation ships Streamline: sl.interposer.dll and sl.dlss_g.dll beside its nvngx_dlssg.dll (all
// eleven copies in the nine such games checked on 23 Dec 2026). NVIDIA's model alone proves nothing: players and tools leave
// a copy beside games that never call it (Red Dead Redemption 2), and NGX loads it from there when the game starts its DLSS.
// A model alone counts only where one of the game's modules asks NGX for frame generation without Streamline, as RTX Remix
// does. Such a module holds the name of the model's first input; none of the six DLSS-only games checked has one.
#include "engine_module.h"
#include "scene_feed/live_policy.h"
#include "xess/module_list.h"
#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

namespace scene_feed::game_files
{
inline constexpr const wchar_t* kModel = L"nvngx_dlssg.dll";
inline constexpr const wchar_t* kStreamlinePlugin = L"sl.dlss_g.dll";
inline constexpr const char* kModelInput = "DLSSG.Backbuffer";      // NVSDK_NGX_DLSSG_Parameter_Backbuffer
// Folders that hold the mod's own or another tool's copies of the runtimes.
inline constexpr const wchar_t* kSkippedFolders[] = { L"MFGUnlock-Streamline", L"RTXMFG-Streamline", L"RTXMFG-XeSS", L"OptiScaler", L"reshade-shaders",
    // MFG Unlock: an upscaler mod of Resident Evil 4's, with Streamline and DLSS of its own. Left behind without its DLL it
    // made the game look like one that has DLSS; running, its modules are seen by InputModuleLoaded.
    L"RE4RS" };
inline constexpr uint32_t kMostEntries = 40000;
inline constexpr int kGameDepth = 6, kEngineDepth = 8;

// Both absolute, `folder` without its trailing separator.
inline bool Under(const std::wstring& path, const std::wstring& folder) noexcept
{
    return !folder.empty() && path.size() > folder.size() + 1 && path[folder.size()] == L'\\'
        && !_wcsnicmp(path.c_str(), folder.c_str(), folder.size());
}

struct Search
{
    const wchar_t* executable = nullptr;    // the game's, with its path
    const wchar_t* selected = nullptr;      // the folder of the mod's own Streamline files
    std::vector<const wchar_t*> names;      // the files looked for: the first one met ends the search
    uint32_t entries = 0;
    std::wstring found;                     // that file
    std::wstring model;                     // the first kModel met, which ends nothing
    bool plugin = false;                    // kStreamlinePlugin was met, which ends nothing either

    bool Complete() const noexcept { return entries <= kMostEntries; }
};

inline void SearchFolder(const std::wstring& folder, int depth, Search& search)
{
    if (depth < 0 || !search.Complete() || !search.found.empty()) return;
    WIN32_FIND_DATAW data{};
    const HANDLE find = FindFirstFileExW((folder + L"\\*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        ++search.entries;
        if (data.cFileName[0] == L'.') continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            bool skipped = false;
            for (const wchar_t* name : kSkippedFolders) skipped = skipped || !_wcsicmp(data.cFileName, name);
            if (!skipped) SearchFolder(folder + L"\\" + data.cFileName, depth - 1, search);
            continue;
        }
        const bool model = search.model.empty() && !_wcsicmp(data.cFileName, kModel);
        const bool plugin = !_wcsicmp(data.cFileName, kStreamlinePlugin);
        bool wanted = false;
        for (const wchar_t* name : search.names) wanted = wanted || !_wcsicmp(data.cFileName, name);
        if ((!model && !plugin && !wanted)
            || live_policy::PrivateRuntimeFile(folder.c_str(), search.selected, search.executable, data.cFileName)) continue;
        search.plugin = search.plugin || plugin;
        if (wanted || model) (wanted ? search.found : search.model) = folder + L"\\" + data.cFileName;
    } while (search.found.empty() && search.Complete() && FindNextFileW(find, &data));
    FindClose(find);
}

// The game's folder tree: from the executable's folder up to two levels (an Unreal game keeps its plug-ins beside
// Binaries\Win64), never into a library folder that holds other games. "" for a path without a folder.
inline std::wstring Root(const std::wstring& executable)
{
    std::wstring root(executable);
    size_t cut = root.find_last_of(L"\\/");
    if (cut == std::wstring::npos) return {};
    root.resize(cut);
    for (int level = 0; level < 2; ++level) {
        cut = root.find_last_of(L"\\/");
        if (cut == std::wstring::npos || cut < 3) break;                       // a drive's root
        const std::wstring parent = root.substr(0, cut);
        const size_t name = parent.find_last_of(L"\\/");
        if (name == std::wstring::npos || name < 2) break;                     // the parent is a drive's root
        if (!_wcsicmp(parent.c_str() + name + 1, L"common")) break;            // Steam: common\<game>
        const std::wstring leaf = root.substr(cut + 1);
        // Only the engine's usual binary folders are climbed out of; anything else is taken as the game's root.
        if (_wcsicmp(leaf.c_str(), L"Win64") && _wcsicmp(leaf.c_str(), L"Binaries") && _wcsicmp(leaf.c_str(), L"x64")
            && _wcsicmp(leaf.c_str(), L"bin") && _wcsicmp(leaf.c_str(), L"Game")) break;
        root = parent;
    }
    return root;
}

// An Unreal game's Engine folder, beside the project's (the root): Streamline can be one of the engine's plug-ins there.
// "" without one.
inline std::wstring EngineBeside(const std::wstring& root)
{
    const size_t cut = root.find_last_of(L"\\/");
    if (cut == std::wstring::npos) return {};
    std::wstring engine = root.substr(0, cut) + L"\\Engine";
    const DWORD attributes = GetFileAttributesW(engine.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) ? engine : std::wstring{};
}

// The image's initialized data: committed, readable pages outside its code. A guarded page is a protector's and is not
// touched.
inline bool DataHolds(HMODULE image, const char* text) noexcept
{
    const auto base = reinterpret_cast<const uint8_t*>(image);
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return false;
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (!(section->Characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA)
            || (section->Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_DISCARDABLE))
            || !memcmp(section->Name, ".rsrc", 6) || section->VirtualAddress >= imageSize) continue;
        const uint8_t* at = base + section->VirtualAddress;
        const uint8_t* const end = at + (std::min)(size_t(section->Misc.VirtualSize), imageSize - section->VirtualAddress);
        while (at < end) {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(at, &memory, sizeof(memory)) != sizeof(memory) || !memory.RegionSize) return false;
            const uint8_t* const stop = (std::min)(static_cast<const uint8_t*>(memory.BaseAddress) + memory.RegionSize, end);
            // Exactly these protections: PAGE_GUARD and the other modifiers make the value another one.
            const bool readable = memory.State == MEM_COMMIT && memory.AllocationBase == image
                && (memory.Protect == PAGE_READONLY || memory.Protect == PAGE_READWRITE || memory.Protect == PAGE_WRITECOPY);
            if (readable && engine_module::Find(at, size_t(stop - at), 0, text) < size_t(stop - at)) return true;
            at = stop;
        }
    }
    return false;
}

// Reads the image's data pages, which may come from disk, so never under the loader lock; the caller holds a reference to
// the image.
inline bool ImageHolds(HMODULE image, const char* text) noexcept
{
    if (!image || !text || !*text) return false;
    __try { return DataHolds(image, text); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Whether a module of the game's (loaded from `root` or the Engine folder beside it, `self` and vendors' libraries aside)
// asks NGX for frame generation itself. `checked`: the modules already found not to, so that a later call reads only the
// new ones. True also when the modules cannot be listed: the model then keeps the feed out.
inline bool GameAsksForFrames(const std::wstring& root, HMODULE self, std::vector<HMODULE>& checked,
    const char* text = kModelInput)
{
    std::vector<HMODULE> modules;
    xess_mod::ModuleListStats stats;
    if (root.empty() || !xess_mod::LoadedModules(modules, stats, xess_mod::ToolhelpList::eFallback)) return true;
    const std::wstring engine = EngineBeside(root);
    for (const HMODULE module : modules) {
        if (module == self || std::find(checked.begin(), checked.end(), module) != checked.end()) continue;
        wchar_t name[2048]{};
        const DWORD length = GetModuleFileNameW(module, name, DWORD(std::size(name)));
        if (!length || length >= std::size(name)) continue;
        const std::wstring path(name, length);
        if (!Under(path, root) && !Under(path, engine)) continue;
        const size_t cut = path.find_last_of(L"\\/");
        if (engine_module::Middleware(path.c_str() + (cut == std::wstring::npos ? 0 : cut + 1))) continue;
        HMODULE held = nullptr;                                                // stays loaded over the search
        if (!GetModuleHandleExW(0, path.c_str(), &held) || !held) continue;
        const bool asks = ImageHolds(held, text);
        FreeLibrary(held);
        if (asks) return true;
        checked.push_back(module);
    }
    return false;
}

// `path` as the player finds it from the game's folder: relative to `root`, else the file's name alone. UTF-8 for the menu.
inline std::string ShownPath(const std::wstring& path, const std::wstring& root)
{
    const size_t cut = path.find_last_of(L"\\/");
    const std::wstring shown = path.substr(Under(path, root) ? root.size() + 1 : cut == std::wstring::npos ? 0 : cut + 1);
    const int bytes = shown.empty() ? 0
        : WideCharToMultiByte(CP_UTF8, 0, shown.c_str(), int(shown.size()), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string text(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, shown.c_str(), int(shown.size()), text.data(), bytes, nullptr, nullptr);
    return text;
}
}
