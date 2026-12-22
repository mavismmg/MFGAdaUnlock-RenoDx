// slowspells.1: the mod's own time on the game's threads, for the log. Read as totals at every frame
// (live_policy::FrameSpans). A timer costs two reads of the performance counter, and stands only where there is work
// to time, not in every hooked call.
#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>

namespace scene_feed::cost
{
// What the game writes into its constant buffers, copied; the render targets it binds; its full-screen and compute
// passes, with DLSS in the anti-aliasing's place; and the feed at the present.
enum Part : uint32_t { kBuffers, kTargets, kPasses, kPresent, kParts };
inline std::atomic<uint64_t> gTicks[kParts]{}, gCalls[kParts]{};

inline uint64_t Now() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return uint64_t(now.QuadPart);
}
inline double Milliseconds(uint64_t ticks) noexcept
{
    static const double perTick = []() {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart > 0 ? 1000.0 / double(frequency.QuadPart) : 0.0;
    }();
    return double(ticks) * perTick;
}
inline uint64_t Total() noexcept
{
    uint64_t total = 0;
    for (const std::atomic<uint64_t>& ticks : gTicks) total += ticks.load(std::memory_order_relaxed);
    return total;
}

class Timer
{
public:
    explicit Timer(Part part) noexcept : part_(part), start_(Now()) {}
    ~Timer()
    {
        gTicks[part_].fetch_add(Now() - start_, std::memory_order_relaxed);
        gCalls[part_].fetch_add(1, std::memory_order_relaxed);
    }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

private:
    const Part part_;
    const uint64_t start_;
};
}
