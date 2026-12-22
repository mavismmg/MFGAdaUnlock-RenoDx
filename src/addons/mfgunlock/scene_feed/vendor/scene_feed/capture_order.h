#pragma once

#include <d3d12.h>
#include <algorithm>
#include <array>
#include <cstdint>

namespace scene_feed::order
{
// DX12 can express a transition as a linear index, a rectangular range,
// or ALL_SUBRESOURCES. Only the colour/depth plane of a single view is read.
inline bool Includes(const D3D12_BARRIER_SUBRESOURCE_RANGE& r, UINT mip, UINT slice, UINT mips) noexcept
{
    if (!mips || mip >= mips) return false;
    if (!r.NumMipLevels)
        return r.IndexOrFirstMipLevel == UINT32_MAX || r.IndexOrFirstMipLevel == slice * uint64_t(mips) + mip;
    return !r.FirstPlane && r.NumPlanes && mip >= r.IndexOrFirstMipLevel && mip - r.IndexOrFirstMipLevel < r.NumMipLevels
        && slice >= r.FirstArraySlice && slice - r.FirstArraySlice < r.NumArraySlices;
}
inline bool IncludesBase(const D3D12_BARRIER_SUBRESOURCE_RANGE& r) noexcept { return Includes(r, 0, 0, 1); }

inline bool DirectLayout(D3D12_BARRIER_LAYOUT layout) noexcept
{
    switch (layout) {
    case D3D12_BARRIER_LAYOUT_COMMON:
    case D3D12_BARRIER_LAYOUT_GENERIC_READ:
    case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ:
    case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
    case D3D12_BARRIER_LAYOUT_COPY_SOURCE:
    case D3D12_BARRIER_LAYOUT_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE:
    case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
        return true;
    default: return false;
    }
}

struct Layout
{
    D3D12_BARRIER_LAYOUT before = D3D12_BARRIER_LAYOUT_UNDEFINED, after = D3D12_BARRIER_LAYOUT_UNDEFINED;
    D3D12_BARRIER_SYNC syncBefore{}, syncAfter{};
    D3D12_BARRIER_ACCESS accessBefore{}, accessAfter{};
    bool discard = false;
    D3D12_BARRIER_SUBRESOURCE_RANGE range{};
    bool Complete() const noexcept
    {
        return syncAfter != D3D12_BARRIER_SYNC_SPLIT && syncBefore != D3D12_BARRIER_SYNC_SPLIT
            && after != D3D12_BARRIER_LAYOUT_UNDEFINED;
    }
    static Layout Read(const D3D12_TEXTURE_BARRIER& b) noexcept
    {
        return {b.LayoutBefore, b.LayoutAfter, b.SyncBefore, b.SyncAfter, b.AccessBefore, b.AccessAfter,
            (uint32_t(b.Flags) & uint32_t(D3D12_TEXTURE_BARRIER_FLAG_DISCARD)) != 0, b.Subresources};
    }
};

// The feed uses its own ExecuteCommandLists scope. There is no earlier or later
// access to the source there. Restore the game's layout, even for direct-specific
// layouts. Destination resources are private and remain on their legacy path.
inline D3D12_TEXTURE_BARRIER ForCopy(ID3D12Resource* resource, D3D12_BARRIER_LAYOUT layout, bool restore,
    UINT mip = 0, UINT slice = 0) noexcept
{
    D3D12_TEXTURE_BARRIER b{};
    b.pResource = resource;
    b.LayoutBefore = restore ? D3D12_BARRIER_LAYOUT_COPY_SOURCE : layout;
    b.LayoutAfter = restore ? layout : D3D12_BARRIER_LAYOUT_COPY_SOURCE;
    b.SyncBefore = restore ? D3D12_BARRIER_SYNC_COPY : D3D12_BARRIER_SYNC_NONE;
    b.SyncAfter = restore ? D3D12_BARRIER_SYNC_NONE : D3D12_BARRIER_SYNC_COPY;
    b.AccessBefore = restore ? D3D12_BARRIER_ACCESS_COPY_SOURCE : D3D12_BARRIER_ACCESS_NO_ACCESS;
    b.AccessAfter = restore ? D3D12_BARRIER_ACCESS_NO_ACCESS : D3D12_BARRIER_ACCESS_COPY_SOURCE;
    b.Subresources = {mip,1,slice,1,0,1};
    return b;
}

inline constexpr uint32_t kQueues = 16, kFences = 64, kInvalid = UINT32_MAX;
struct Ticket { uint32_t queue = kInvalid; uint64_t value = 0; };

// Queue and fence indices refer to strong identities held by the observer for
// this attachment. Track only observed, successful, monotonically increasing
// signals with a single producer. Cross-queue visibility is never inferred from
// CPU submission order, frame counters or GetCompletedValue alone.
class Order
{
    using Clock = std::array<uint64_t, kQueues>;
    struct Timeline { Clock seen{}; uint64_t value = 0; uint32_t writer = kInvalid; bool refused = false; };
    std::array<Clock, kQueues> clocks_{};
    std::array<Timeline, kFences> fences_{};
    std::array<uint32_t, kQueues> active_{};
    // ExecuteCommandLists may be entered by different CPU threads at once.
    // The order of entry is then insufficient to reconstruct resource state.
    Clock disputedThrough_{};
public:
    Ticket Begin(uint32_t q) noexcept
    {
        if (q >= kQueues) return {};
        const uint64_t next = ++clocks_[q][q];
        if (++active_[q] > 1) disputedThrough_[q] = next;
        return {q, next};
    }
    void Complete(Ticket t) noexcept
    {
        if (t.queue < kQueues && active_[t.queue]) --active_[t.queue];
    }
    bool Reliable(Ticket t) const noexcept
    {
        return t.queue < kQueues && t.value > disputedThrough_[t.queue] && t.value <= clocks_[t.queue][t.queue];
    }
    bool Ordered(uint32_t reader, Ticket producer) const noexcept
    {
        return reader < kQueues && Reliable(producer)
            && clocks_[reader][producer.queue] >= producer.value;
    }
    bool Finished(Ticket t) const noexcept
    {
        return Reliable(t) && !active_[t.queue] && clocks_[t.queue][t.queue] == t.value;
    }
    Ticket Snapshot(uint32_t q) const noexcept
    {
        if (q >= kQueues || active_[q]) return {};
        return {q,clocks_[q][q]};
    }
    bool Published(uint32_t f, uint64_t value) const noexcept
    {
        return f < kFences && value && !fences_[f].refused && fences_[f].value == value;
    }
    void Reject(uint32_t f) noexcept
    {
        if (f >= kFences || fences_[f].refused) return;
        fences_[f].refused = true;
        // A CPU signal or fence rewind may also satisfy an already queued wait.
        // Keep local ordering but require fresh evidence for dependent queues.
        for (uint32_t i = 0; i < kQueues; ++i)
            for (uint32_t j = 0; j < kQueues; ++j) if (i != j) clocks_[i][j] = 0;
        for (auto& other : fences_) other.seen = {};
    }
    bool Signal(uint32_t f, uint64_t value, Ticket writer, uint64_t completed) noexcept
    {
        if (f >= kFences) return false;
        Timeline& line = fences_[f];
        if (line.refused || value <= completed || value <= line.value || value == UINT64_MAX
            || (line.writer != kInvalid && writer.queue != line.writer) || writer.queue >= kQueues
            || active_[writer.queue] || writer.value != clocks_[writer.queue][writer.queue]) {
            Reject(f);
            return false;
        }
        line.value = value;
        line.writer = writer.queue;
        line.seen = clocks_[writer.queue];
        return true;
    }
    bool Wait(uint32_t reader, uint32_t f, uint64_t value) noexcept
    {
        if (reader >= kQueues || f >= kFences || !value || active_[reader]) return false;
        const Timeline& line = fences_[f];
        if (line.refused || line.value != value || line.writer == kInvalid) return false;
        auto& clock = clocks_[reader];
        for (uint32_t i = 0; i < kQueues; ++i) clock[i] = (std::max)(clock[i], line.seen[i]);
        return true;
    }
};
}
