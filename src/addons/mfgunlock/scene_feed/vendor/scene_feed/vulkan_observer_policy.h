#pragma once
// SceneFeed live: the Vulkan observer's decisions (vulkan_observer.h), without a Vulkan header so tests/scene_feed checks
// them on the CPU. Formats and layouts are numbers of vulkan_core.h.
#include "scene_feed/live_policy.h"
#include <algorithm>
#include <cstdint>

namespace scene_feed::vulkan_observer
{
constexpr bool DepthFormat(int32_t format) noexcept { return format >= 124 && format <= 130 && format != 127; }   // not S8_UINT
constexpr bool StencilToo(int32_t format) noexcept { return format >= 128 && format <= 130; }
// Screen-space vectors a sampled copy keeps whole: two floats. As live_policy::VelocityRank ranks them.
constexpr uint32_t VelocityRank(int32_t format) noexcept { return format == 83 ? 6u : format == 103 ? 4u : 0u; }
// VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL and DEPTH_READ_ONLY_OPTIMAL name the depth half of a depth-stencil image alone.
constexpr bool DepthHalfLayout(int32_t layout) noexcept { return layout == 1000241000 || layout == 1000241001; }

// When to copy an attachment. A frame draws its scene in one or many passes, and what the image holds after the last of
// them is wanted, but nothing says that a pass is the last. So the passes are counted from one clear to the next, and the
// copy is made where the last run ended. Until that is known, or where a frame runs otherwise, a copy is made early and
// again once much more was drawn; the reader takes the one with the most draws behind it.
class CopyPlan
{
public:
    explicit CopyPlan(uint32_t minimum = live_policy::kMinSceneDraws) noexcept : minimum_(minimum) {}

    // The image was cleared (or a frame ended without one): what is drawn from here on is another run.
    void Clear() noexcept
    {
        // A run far smaller than the scene's is something else drawn into the same image (a weapon, an icon).
        if (draws_ >= minimum_ && draws_ * 2 >= total_) { expected_ = ends_; total_ = draws_; smaller_ = 0; }
        else if (draws_ >= minimum_ && ++smaller_ >= kSmallerRuns) { expected_ = ends_; total_ = draws_; smaller_ = 0; }
        ends_ = draws_ = copied_ = copies_ = 0;
        cleared_ = true;
    }
    // Once a present: a game that never clears it starts its next run here.
    void Present() noexcept
    {
        if (!cleared_) Clear();
        cleared_ = false;
    }
    // Draws of a pass after which nothing may be recorded (a suspended one).
    void Add(uint32_t draws) noexcept { draws_ += draws; }
    // A pass over it ended. True: copy it now.
    bool End(uint32_t draws) noexcept
    {
        if (!draws) return false;
        draws_ += draws;
        ++ends_;
        if (draws_ < minimum_ || copies_ >= kMostCopies) return false;
        const bool last = expected_ && ends_ == expected_;
        const bool nearly = expected_ && !copied_ && uint64_t(draws_) * 10 >= uint64_t(total_) * 9;
        const bool longer = expected_ && ends_ > expected_ && uint64_t(draws_) * 10 >= uint64_t(copied_) * 11;
        const bool unknown = !expected_ && (!copied_ || draws_ / 3 >= copied_);
        if (!last && !nearly && !longer && !unknown) return false;
        copied_ = draws_;
        ++copies_;
        return true;
    }
    uint32_t Draws() const noexcept { return draws_; }          // in this run so far
    uint32_t Expected() const noexcept { return expected_; }

    static constexpr uint32_t kMostCopies = 4;      // a run
    static constexpr uint32_t kSmallerRuns = 24;    // this many small ones in a row: the scene itself became small

private:
    uint32_t minimum_;
    uint32_t ends_ = 0, draws_ = 0, copied_ = 0, copies_ = 0;
    uint32_t expected_ = 0, total_ = 0, smaller_ = 0;
    bool cleared_ = false;
};
}
