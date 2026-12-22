#pragma once
// pclping.1: which frame a latency ping belongs to, for the DLSS-G seat (seat_dlssg.cpp). API-free, so the CPU tests
// cover it (tests/scene_feed/latency_ping_tests.cpp).
//
// While a latency tool records (PresentMon --track_pc_latency), Streamline posts a message to the game's window every
// 100 to 300 ms that stands for an input. A game with Reflex of its own answers with the ePCLatencyPing marker, on the
// frame that picks the input up; the tool then knows how long input waits for its frame. A game without Reflex ignores
// the message, so the seat answers for it. Without an answer PresentMon has no PC latency for the game at all.
//
// The frame is counted as the menu's Latency row counts it (latency_monitor.h InputStart), from where the message was
// picked up:
//   on the presenting thread   the frame being made, whose input the game reads now
//   on another thread          the one after it: that thread's game loop is a frame ahead of the presenting thread
// and one frame later for a message picked up once the frame's present began.
#include <atomic>
#include <cstdint>

namespace scene_feed::latency_ping
{
class Tracker
{
public:
    // The presenting thread, after the frame's simulation-start marker.
    void FrameBegan(uint32_t index, uint32_t thread) noexcept
    {
        thread_.store(thread, std::memory_order_relaxed);
        state_.store(uint64_t(index) << 1, std::memory_order_release);
    }

    // The frame's present begins, or the frame is given up.
    void FrameClosed() noexcept { state_.fetch_or(1, std::memory_order_release); }

    // The window's thread, any time: the message was picked up. A newer one replaces one no frame has taken yet, as
    // the tool pairs a marker with the newest message. Never waits: the presenting thread can be in Reflex's sleep.
    void Seen(uint32_t thread) noexcept
    {
        const uint64_t state = state_.load(std::memory_order_acquire);
        const uint32_t index = uint32_t(state >> 1) + uint32_t(state & 1)
            + (thread != thread_.load(std::memory_order_relaxed) ? 1u : 0u);
        wanted_.store(kWanted | index, std::memory_order_release);
    }

    // The presenting thread: true once, for the frame that picked the message up. A message whose frame went by
    // without asking is dropped rather than given to a later frame.
    bool Take(uint32_t index) noexcept
    {
        uint64_t wanted = wanted_.load(std::memory_order_acquire);
        if (!wanted || int32_t(index - uint32_t(wanted)) < 0) return false;
        const uint32_t target = uint32_t(wanted);
        return wanted_.compare_exchange_strong(wanted, 0, std::memory_order_acq_rel) && index == target;
    }

private:
    static constexpr uint64_t kWanted = uint64_t(1) << 32;
    std::atomic<uint64_t> state_{0};   // the frame's index << 1, and whether its present began
    std::atomic<uint32_t> thread_{0};  // the presenting thread
    std::atomic<uint64_t> wanted_{0};  // kWanted | the frame the message belongs to; 0: none
};
}
