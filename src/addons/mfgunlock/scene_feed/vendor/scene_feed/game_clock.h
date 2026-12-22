#pragma once
// gameprofile.7 (V1.8.1): a game whose physics follow its frame rate is held at the rate they are made for, and frame
// generation adds its frames on top. Fallout 4, 22 Dec 2026: 46 real frames a second at first, 120 to 220 once DLSS
// upscaled it, and everything in it moved as much too fast. The arithmetic alone, for tests/scene_feed/live_policy_tests.cpp.
#include <cstdint>

namespace scene_feed::game_clock
{
struct Pace
{
    int64_t last = 0;   // when the frame before was let go
    // When the next frame may begin, `step` after the one before, in the clock's ticks; `now` for one that is late
    // already, which is not made up for. No step: held no longer.
    int64_t Due(int64_t now, int64_t step) noexcept
    {
        if (step <= 0) {
            last = 0;
            return now;
        }
        const int64_t due = last ? last + step : now;
        last = due > now && due - now <= step ? due : now;
        return last;
    }
};
}
