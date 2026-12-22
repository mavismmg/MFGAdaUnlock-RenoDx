#pragma once
#include "../overlay_native.h"
#include <d3d12.h>
#include <array>
#include <cstdint>
#include <span>
#include <utility>

namespace xefg_cuda::wrapped
{
// The Agility fast path moves a list's table into the list on Reset. PinInterface
// correctly declines it. A wrapper can still return that exact list via a public
// base IID. Prove the table storage and the calls used for identification before
// querying it. No table is patched here. CanRecord still requires the exact device,
// an accepted command-list type and the full table range for recording.
inline bool PrivateTable(IUnknown* list, HMODULE runtime) noexcept
{
    if (!list || !runtime) return false;
    auto** const table = *reinterpret_cast<void***>(list);
    const auto object = reinterpret_cast<uintptr_t>(list);
    const auto address = reinterpret_cast<uintptr_t>(table);
    if (address <= object || address - object >= 0x10000 || address % alignof(void*)) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(list, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT ||
        info.Type != MEM_PRIVATE || info.Protect != PAGE_READWRITE) return false;
    const auto start = reinterpret_cast<uintptr_t>(info.BaseAddress);
    constexpr size_t bytes = 36 * sizeof(void*); // through SetComputeRoot32BitConstants
    if (address < start || info.RegionSize < bytes || address - start > info.RegionSize - bytes) return false;
    // IUnknown, ID3D12DeviceChild::GetDevice, ID3D12CommandList::GetType.
    for (unsigned slot : {0u, 1u, 2u, 7u, 8u})
        if (!single_overlay::slots::ImageEntry(runtime, table[slot])) return false;
    return true;
}

inline bool UnwrapList(ID3D12GraphicsCommandList* input, HMODULE runtime,
                       Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& output) noexcept
{
    return single_overlay::native::WalkBases(input, output, [](IUnknown*) noexcept {},
        [runtime](IUnknown* base, Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& result) noexcept {
            if (!PrivateTable(base, runtime)) return false;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> typed;
            if (base->QueryInterface(IID_PPV_ARGS(&typed)) != S_OK || !typed || typed.Get() != base ||
                !PrivateTable(typed.Get(), runtime)) return false;
            result = std::move(typed);
            return true;
        });
}

// Only the pinned images traversed while resolving the installed CUDA device.
// Frames run in reverse order from the runtime up to the provider. Unrelated
// modules, a reversed chain or an unanchored stack cannot qualify a game list.
struct DeviceWrappers
{
    struct Range { uintptr_t begin{}, end{}; };
    std::array<Range, 3> images{};
    size_t count = 0;

    int Index(const void* address) const noexcept
    {
        const auto at = reinterpret_cast<uintptr_t>(address);
        for (size_t i = 0; i < count; ++i)
            if (at >= images[i].begin && at < images[i].end) return int(i);
        return -1;
    }
    template<class IsProvider>
    bool ProviderCaller(const void* caller, std::span<void* const> frames, IsProvider provider) const noexcept
    {
        int index = Index(caller);
        if (index < 0) return false;
        size_t i = 0;
        while (i < frames.size() && frames[i] != caller) ++i;
        for (; i < frames.size(); ++i)
        {
            const int next = Index(frames[i]);
            if (next < 0) return provider(frames[i]);
            if (next > index) return false;
            index = next;
        }
        return false;
    }
};
}
