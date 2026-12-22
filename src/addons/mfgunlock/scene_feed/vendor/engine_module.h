#pragma once
// enginedll.1: tells a game's rendering DLL that looks DirectX up at run time from any other DLL, by what it holds and
// not by its name. Such a DLL imports no DXGI factory. It loads dxgi.dll and d3d11.dll itself and asks GetProcAddress
// for their creation entries, so the names of those entries are strings in its data. Kingdom Come: Deliverance does it
// (CryEngine's renderer, inside WHGame.dll): KingdomCome.exe only loads that DLL, and the menu never saw a swap chain
// (GitHub issue 251).
//
// Holding the names proves only that the DLL can create a device. Overlays, browsers and other mods hold them too, so
// the caller also needs the game's own code to use the DLL (overlay_application_imports.cpp EngineDllNow).
#include "overlay_slots.h"
#include <Windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace engine_module
{
// The first entry of each list starts every other one in it, so one search finds them all.
inline constexpr const char* kFactoryEntries[] = {"CreateDXGIFactory", "CreateDXGIFactory1", "CreateDXGIFactory2"};
inline constexpr const char* kDeviceEntries[] = {"D3D11CreateDevice", "D3D11CreateDeviceAndSwapChain"};

// The first place `text` stands in `data` at or after `from`, else `size`. Horspool's search: a 17-letter name skips up
// to 17 bytes a step, so the tens of megabytes of a large engine DLL take a few milliseconds.
inline size_t Find(const uint8_t* data, size_t size, size_t from, const char* text) noexcept
{
    const size_t length = strlen(text);
    if (!length || length > 255 || size < length) return size;
    uint8_t skip[256];
    memset(skip, int(length), sizeof(skip));
    for (size_t i = 0; i + 1 < length; ++i) skip[uint8_t(text[i])] = uint8_t(length - 1 - i);
    for (size_t at = from; at <= size - length; at += skip[data[at + length - 1]])
        if (data[at + length - 1] == uint8_t(text[length - 1]) && !memcmp(data + at, text, length)) return at;
    return size;
}

// Whether a string starts at `at`. The byte before it need not be NUL (a constant may stand there), but four printable
// characters in a row are text that runs into it: "Failed to call CreateDXGIFactory1" is a message, not a lookup.
inline bool StartsString(const uint8_t* data, size_t at) noexcept
{
    for (size_t i = 1; i <= 4; ++i)
        if (i > at || data[at - i] < 0x20 || data[at - i] > 0x7E) return true;
    return false;
}

// Whether the whole string at `at` is one of `entries`, its closing NUL included.
template<size_t N> bool IsEntry(const uint8_t* data, size_t size, size_t at, const char* const (&entries)[N]) noexcept
{
    if (!StartsString(data, at)) return false;
    for (const char* entry : entries)
    {
        const size_t bytes = strlen(entry) + 1;
        if (bytes <= size - at && !memcmp(data + at, entry, bytes)) return true;
    }
    return false;
}

namespace detail
{
// An entry the import table names is bound by Windows, not looked up: its name stands in the image too.
inline bool ImportedName(HMODULE image, const uint8_t* text) noexcept
{
    bool imported = false;
    single_overlay::slots::VisitImports(image, [&](const char* name, void**) {
        imported = imported || reinterpret_cast<const uint8_t*>(name) == text;
        return !imported;
    });
    return imported;
}

template<size_t N>
bool NamesEntry(HMODULE image, const uint8_t* data, size_t size, const char* const (&entries)[N]) noexcept
{
    for (size_t at = Find(data, size, 0, entries[0]); at < size; at = Find(data, size, at + 1, entries[0]))
        if (IsEntry(data, size, at, entries) && !ImportedName(image, data + at)) return true;
    return false;
}

// The image's initialized data: committed, readable pages outside its code. A guarded page is a protector's and is not
// touched. Resources and relocations hold no lookup strings.
inline bool DataNamesEntry(HMODULE image) noexcept
{
    const auto base = reinterpret_cast<const uint8_t*>(image);
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return false;
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
    {
        if (!(section->Characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA)
            || (section->Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_DISCARDABLE))
            || !memcmp(section->Name, ".rsrc", 6) || section->VirtualAddress >= imageSize) continue;
        const uint8_t* at = base + section->VirtualAddress;
        const uint8_t* const end = at + (std::min)(size_t(section->Misc.VirtualSize), imageSize - section->VirtualAddress);
        while (at < end)
        {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(at, &memory, sizeof(memory)) != sizeof(memory) || !memory.RegionSize) return false;
            const uint8_t* const region = static_cast<const uint8_t*>(memory.BaseAddress) + memory.RegionSize;
            const uint8_t* const stop = (std::min)(region, end);
            // Exactly these protections: PAGE_GUARD and the other modifiers make the value another one.
            const bool readable = memory.State == MEM_COMMIT && memory.AllocationBase == image
                && (memory.Protect == PAGE_READONLY || memory.Protect == PAGE_READWRITE || memory.Protect == PAGE_WRITECOPY);
            if (readable && (NamesEntry(image, at, size_t(stop - at), kFactoryEntries)
                    || NamesEntry(image, at, size_t(stop - at), kDeviceEntries))) return true;
            at = stop;
        }
    }
    return false;
}

inline bool Check(HMODULE image) noexcept
{
    bool resolver = false, factory = false;
    single_overlay::slots::VisitImports(image, [&](const char* name, void**) {
        resolver = resolver || !strcmp(name, "GetProcAddress");
        for (const char* entry : kFactoryEntries) factory = factory || !strcmp(name, entry);
        return true;
    });
    return resolver && !factory && DataNamesEntry(image);
}
}

// Whether `image` looks up a DXGI factory or D3D11 device creation entry with its own GetProcAddress import. False for
// one that imports a factory entry: that import is the way to its swap chain and has a rule of its own. Reads the
// image's data pages, which may come from disk, so never under the loader lock; the caller holds a reference to it.
inline bool LooksUpDirectX(HMODULE image) noexcept
{
    if (!image) return false;
    __try { return detail::Check(image); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Libraries that games ship and that create devices of their own: vendor SDKs, browsers, window toolkits, store and chat
// overlays, video players, capture tools, other graphics mods. The game's executable may well link them or ask them for
// entries. Checked on 22 Dec 2026 against 4190 DLLs in 197 game folders: apart from these and the DLLs named
// as Windows' own, the names were found only in UnityPlayer.dll, Frostbite's renderer DLL and one script extender mod.
inline bool Middleware(const wchar_t* leaf) noexcept
{
    if (!leaf) return true;
    for (const wchar_t* prefix : {L"sl.", L"nvngx", L"_nvngx", L"nvapi", L"amd_", L"ffx_", L"libxe", L"gfsdk", L"gfesdk",
            L"ansel", L"nvlowlatency", L"nvcamera", L"dlss", L"optiscaler", L"reshade", L"specialk", L"libcef", L"libegl",
            L"libglesv2", L"webview2", L"qt5", L"qt6", L"sdl2", L"sdl3", L"eossdk", L"eosovh", L"galaxy", L"steam_api",
            L"discord", L"openvr_api", L"openxr_loader", L"bink", L"dstorage", L"dxcompiler", L"dxil", L"d3d12sdklayers",
            L"winpix", L"renderdoc", L"nvperf", L"avcodec", L"avdevice", L"avfilter", L"avformat", L"avutil", L"opencv_",
            L"libvlc", L"libmpv", L"simplygon", L"nw.dll"})
        if (!_wcsnicmp(leaf, prefix, wcslen(prefix))) return true;
    return false;
}

// A DLL that carries the name of one of Windows' own (dinput8.dll, version.dll, d3dcompiler_47.dll) is a mod's way in or
// a copy of Microsoft's, never the engine.
inline bool WindowsName(const wchar_t* leaf) noexcept
{
    wchar_t path[MAX_PATH]{};
    const UINT count = GetSystemDirectoryW(path, MAX_PATH);
    return !leaf || !count || count >= MAX_PATH || wcscat_s(path, L"\\") || wcslen(path) + wcslen(leaf) >= MAX_PATH
        || wcscat_s(path, leaf) || GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

// A wrapper of DXGI or Direct3D under a name of its own exports what an engine only asks for.
inline bool ExportsDirectX(HMODULE image) noexcept
{
    for (const char* entry : kFactoryEntries) if (GetProcAddress(image, entry)) return true;
    for (const char* entry : kDeviceEntries) if (GetProcAddress(image, entry)) return true;
    return false;
}
}
