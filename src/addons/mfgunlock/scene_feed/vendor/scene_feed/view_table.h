#pragma once
// SceneFeed live, DirectX 12 (V1.8.1): what the views of a game's descriptor heaps show, by descriptor handle.
//
// A game makes a view once, in a heap only the CPU reads, and copies it into the heap its shaders read each time a pass
// needs it. That second heap is a ring of up to a million places, so the copies are many and soon written over, while
// the view they come from is never made again. Kept in one table of fixed places, the copies pushed out the views they
// were copied from, one by one: two minutes into an Unreal Engine 5 game hardly a pass was still readable. So a view
// that was made is kept by its handle until the handle is written again, and only the copies share the fixed places,
// where the latest ones are.
//
// Any thread may call any of it. No device and no descriptor is touched: a handle is a number here.
#include <Windows.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>

namespace scene_feed
{
template<class View, size_t kSlots = (size_t(1) << 18), size_t kMade = (size_t(1) << 19)>
class ViewTable
{
    static_assert(kSlots && (kSlots & (kSlots - 1)) == 0);
    static constexpr size_t kShards = 64, kPages = size_t(1) << 16;
    static_assert(kMade >= kShards);

    class Shared
    {
        SRWLOCK& lock_;
    public:
        explicit Shared(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockShared(&lock_); }
        ~Shared() { ReleaseSRWLockShared(&lock_); }
        Shared(const Shared&) = delete;
        Shared& operator=(const Shared&) = delete;
    };
    class Exclusive
    {
        SRWLOCK& lock_;
    public:
        explicit Exclusive(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
        ~Exclusive() { ReleaseSRWLockExclusive(&lock_); }
        Exclusive(const Exclusive&) = delete;
        Exclusive& operator=(const Exclusive&) = delete;
    };
    // A handle can be rewritten in place while another heap maps into its slot: each view is published in one operation.
    struct Slot
    {
        SRWLOCK lock = SRWLOCK_INIT;
        uintptr_t handle = 0;
        View view{};
    };
    struct Shard
    {
        SRWLOCK lock = SRWLOCK_INIT;
        std::unordered_map<uintptr_t, View> views;
    };
    std::unique_ptr<Slot[]> slots_ = std::make_unique<Slot[]>(kSlots);
    std::unique_ptr<Shard[]> shards_ = std::make_unique<Shard[]>(kShards);
    // Which 4 KB pages of handles a view was ever made in. Wrong only towards yes: a copy into the ring, by far the most
    // common call, need not look among the made ones.
    std::array<std::atomic<uint64_t>, kPages / 64> pages_{};
    std::atomic<size_t> made_{0};

    static size_t PageOf(uintptr_t handle) noexcept { return size_t((uint64_t(handle >> 12) * 0x9E3779B97F4A7C15ull) >> 48); }
    Shard& ShardOf(uintptr_t handle) noexcept { return shards_[size_t((uint64_t(handle) * 0x9E3779B97F4A7C15ull) >> 58)]; }
    Slot& SlotOf(uintptr_t handle, size_t increment) noexcept { return slots_[size_t(handle / (increment ? increment : 32u)) & (kSlots - 1)]; }
    bool Marked(uintptr_t handle) const noexcept
    {
        const size_t page = PageOf(handle);
        return ((pages_[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1) != 0;
    }
    bool Keep(uintptr_t handle, const View& view) noexcept
    {
        try {
            const size_t page = PageOf(handle);
            pages_[page >> 6].fetch_or(1ull << (page & 63), std::memory_order_acq_rel);
            Shard& shard = ShardOf(handle);
            Exclusive guard(shard.lock);
            const auto found = shard.views.find(handle);
            if (found != shard.views.end()) {
                found->second = view;
                return true;
            }
            if (shard.views.size() >= kMade / kShards) return false;
            shard.views.emplace(handle, view);
            made_.fetch_add(1, std::memory_order_relaxed);
            return true;
        } catch (...) { return false; }
    }
    bool Forget(uintptr_t handle, View* old) noexcept
    {
        if (!Marked(handle)) return false;
        Shard& shard = ShardOf(handle);
        {
            Shared guard(shard.lock);
            if (shard.views.find(handle) == shard.views.end()) return false;
        }
        Exclusive guard(shard.lock);
        const auto found = shard.views.find(handle);
        if (found == shard.views.end()) return false;
        if (old) *old = found->second;
        shard.views.erase(found);
        made_.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }
    bool Empty(uintptr_t handle, size_t increment, View* old) noexcept
    {
        Slot& slot = SlotOf(handle, increment);
        Exclusive guard(slot.lock);
        if (slot.handle != handle) return false;
        if (old) *old = slot.view;
        slot.handle = 0;
        return true;
    }

public:
    // The view at `handle` from now on. `made`: the game made it there, and it is kept; else it was copied there, or is of
    // a kind made anew all the time, and may be pushed out by later ones. A handle is in one of the two places only.
    void Put(uintptr_t handle, size_t increment, const View& view, bool made) noexcept
    {
        if (!handle) return;
        if (made && Keep(handle, view)) {
            Empty(handle, increment, nullptr);
            return;
        }
        Forget(handle, nullptr);
        Slot& slot = SlotOf(handle, increment);
        Exclusive guard(slot.lock);
        slot.view = view;
        slot.handle = handle;
    }
    bool Get(uintptr_t handle, size_t increment, View& view) noexcept
    {
        if (!handle) return false;
        if (Marked(handle)) {
            Shard& shard = ShardOf(handle);
            Shared guard(shard.lock);
            const auto found = shard.views.find(handle);
            if (found != shard.views.end()) {
                view = found->second;
                return true;
            }
        }
        Slot& slot = SlotOf(handle, increment);
        Shared guard(slot.lock);
        if (slot.handle != handle) return false;
        view = slot.view;
        return true;
    }
    // Nothing is known of what `handle` shows any more. True: something was, and `old` is it.
    bool Erase(uintptr_t handle, size_t increment, View& old) noexcept
    {
        if (!handle) return false;
        if (Forget(handle, &old)) return true;
        return Empty(handle, increment, &old);
    }
    void Reset() noexcept
    {
        for (size_t index = 0; index < kShards; ++index) {
            Exclusive guard(shards_[index].lock);
            shards_[index].views.clear();
        }
        for (size_t index = 0; index < kSlots; ++index) {
            Exclusive guard(slots_[index].lock);
            slots_[index].handle = 0;
        }
        made_.store(0, std::memory_order_relaxed);
    }
    size_t Made() const noexcept { return made_.load(std::memory_order_relaxed); }
};
}
