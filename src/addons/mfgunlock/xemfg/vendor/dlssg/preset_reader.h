#pragma once
// The provider's cached reader of a driver profile setting, found by its code. From dashdogy/MFG-Unlocker v1.8.0
// (cf1e9ab) source/native/dlssg_preset.cpp, MIT (../LICENSE.dashdogy.txt); only this header around it is ours.
#include "dlssg_preset_config.h"

namespace dlssg_preset
{
inline HMODULE Owner(const void* address) noexcept
{
    HMODULE module = nullptr;
    return address && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
            | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address), &module)
        ? module : nullptr;
}

inline bool OwnedExecutable(HMODULE module, const void* address, size_t size) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    const uintptr_t value = reinterpret_cast<uintptr_t>(address);
    if (!module || !address || !size || !VirtualQuery(address, &memory, sizeof(memory))
        || memory.AllocationBase != module || memory.Type != MEM_IMAGE
        || memory.State != MEM_COMMIT || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        || !(memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    const uintptr_t region = reinterpret_cast<uintptr_t>(memory.BaseAddress);
    return value >= region && value - region < memory.RegionSize
        && size <= memory.RegionSize - (value - region);
}

inline void* FindCachedReader(HMODULE module) noexcept
{
    __try
    {
        const uintptr_t base = reinterpret_cast<uintptr_t>(module);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return nullptr;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC
            || !nt->FileHeader.NumberOfSections || nt->FileHeader.NumberOfSections > 96) return nullptr;
        const auto* sections = IMAGE_FIRST_SECTION(nt);
        const size_t imageSize = nt->OptionalHeader.SizeOfImage;
        if (imageSize < 4096 || imageSize > 1024u*1024u*1024u
            || reinterpret_cast<uintptr_t>(sections + nt->FileHeader.NumberOfSections) - base > imageSize) return nullptr;
        // mov ecx,FG preset key; call bool(uint32_t,uint32_t*); test al; jz.
        constexpr uint8_t prefix[]{0xb9,0xf1,0x1d,0xe4,0x10,0xe8};
        constexpr uint8_t suffix[]{0x84,0xc0,0x0f,0x84};
        constexpr uint8_t prologue[]{0x48,0x89,0x5c,0x24,0x10,0x89,0x4c,0x24,0x08,
            0x57,0x48,0x83,0xec,0x20,0x48,0x8b,0xfa,0x8b,0xd9};
        void* selected = nullptr;
        for (unsigned i = 0; i != nt->FileHeader.NumberOfSections; ++i)
        {
            const auto& section = sections[i];
            if (!(section.Characteristics & IMAGE_SCN_MEM_EXECUTE) || section.VirtualAddress >= imageSize) continue;
            const size_t length = std::min<size_t>(section.Misc.VirtualSize, imageSize-section.VirtualAddress);
            const auto* start = reinterpret_cast<const uint8_t*>(base+section.VirtualAddress);
            for (size_t offset = 0; offset+18 <= length; ++offset)
            {
                const auto* call = start+offset;
                if (memcmp(call, prefix, sizeof(prefix)) || memcmp(call+10, suffix, sizeof(suffix))) continue;
                int32_t callOffset = 0, branchOffset = 0;
                memcpy(&callOffset, call+6, 4); memcpy(&branchOffset, call+14, 4);
                const uintptr_t target = reinterpret_cast<uintptr_t>(call+10)+callOffset;
                const uintptr_t branch = reinterpret_cast<uintptr_t>(call+18)+branchOffset;
                if (target < base || target-base >= imageSize || sizeof(prologue) > imageSize-(target-base)
                    || !OwnedExecutable(module, call, 18)
                    || !OwnedExecutable(module, reinterpret_cast<void*>(target), sizeof(prologue))
                    || !OwnedExecutable(module, reinterpret_cast<void*>(branch), 1)
                    || memcmp(reinterpret_cast<void*>(target), prologue, sizeof(prologue))) return nullptr;
                DWORD64 owner = 0;
                const auto* function = RtlLookupFunctionEntry(target, &owner, nullptr);
                const uintptr_t pdata = reinterpret_cast<uintptr_t>(function);
                if (!function || owner != base || pdata < base || pdata-base >= imageSize
                    || sizeof(*function) > imageSize-(pdata-base) || Owner(function) != module
                    || base+function->BeginAddress != target
                    || function->EndAddress <= function->BeginAddress || function->EndAddress > imageSize
                    || function->UnwindData >= imageSize
                    || (selected && selected != reinterpret_cast<void*>(target))) return nullptr;
                // 310.9.16 reads the key at two call sites (settings and their report); one reader only.
                selected = reinterpret_cast<void*>(target);
            }
        }
        return selected;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
}
