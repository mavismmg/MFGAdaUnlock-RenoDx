// SPDX-License-Identifier: MIT
#pragma once
// 32-bit games: the panel's mouse where the game holds the real one (held_mouse_tests.cpp).
//
// A game that takes the mouse for itself (DirectInput's exclusive mode: Grand Theft Auto IV) leaves its window without
// mouse messages, and Windows' cursor without movement. The device itself can still be read, by the helper, as any
// program in the background may (raw input). Messages are the rule; the device speaks only once it moved, or was
// clicked, and no message came of it.
#include "link.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace scene_feed::game32
{
// Messages, by their numbers: this header is also built without windows.h.
inline constexpr uint32_t kMouseMove = 0x200, kLeftDown = 0x201, kLeftUp = 0x202, kLeftTwice = 0x203, kRightDown = 0x204, kRightUp = 0x205,
    kMiddleDown = 0x207, kMiddleUp = 0x208, kMouseWheel = 0x20A, kMouseLast = 0x20E;
inline bool IsMouse(uint32_t message) noexcept { return message >= kMouseMove && message <= kMouseLast; }

class HeldMouse
{
public:
    static constexpr uint64_t kPatienceMs = 250;    // a message may be a slow frame late
    static constexpr uint32_t kPatienceFrames = 4;
    static constexpr int kTravel = 30;              // counts of the device
    static constexpr int kNear = kInputScale / 256;

    // The panel opened, with Windows' cursor there (parts of the window: kInputScale).
    void Open(int32_t x, int32_t y) noexcept { *this = {}; open_ = true; x_ = cursorX_ = startX_ = x; y_ = cursorY_ = startY_ = y; }
    void Close() noexcept { *this = {}; }
    bool IsOpen() const noexcept { return open_; }
    bool Held() const noexcept { return held_; }
    int32_t X() const noexcept { return int32_t(x_); }
    int32_t Y() const noexcept { return int32_t(y_); }

    // A frame begins with what the device did (Moved, Pressed): it is ahead of its messages.
    // A message of the game's window. False: the panel is not given it, the device has said the same.
    bool Message(const Input& event) noexcept
    {
        if (!open_ || !IsMouse(event.message)) return true;
        if (event.message == kMouseMove) {
            // Windows also sends moves of a cursor that stands still.
            // The first is compared with where the panel found the cursor, which each process measures in its own way.
            const bool moved = seen_ ? event.x != seenX_ || event.y != seenY_ : std::abs(event.x - startX_) > kNear || std::abs(event.y - startY_) > kNear;
            seen_ = true;
            seenX_ = event.x;
            seenY_ = event.y;
            if (moved) Trust();
        } else if (!held_) {
            const uint32_t message = event.message == kLeftTwice ? kLeftDown : event.message;
            const auto same = std::find_if(waiting_.begin(), waiting_.end(), [&](const Input& one) { return one.message == message; });
            if (same != waiting_.end()) waiting_.erase(same);
        }
        if (held_) return false;
        x_ = event.x;
        y_ = event.y;
        aheadX_ = aheadY_ = 0;
        return true;
    }
    // The device moved: parts of the window, and its own counts.
    void Moved(double x, double y, int counts, uint64_t now) noexcept
    {
        if (!open_) return;
        if (!travel_ && !held_) Since(now);
        travel_ += counts;
        if (held_) { Place(x_ + x, y_ + y); moved_ = true; }
        else { aheadX_ += x; aheadY_ += y; }
    }
    // A device that says places, not moves.
    void MovedTo(double x, double y, uint64_t now) noexcept
    {
        Moved(x - x_ - (held_ ? 0 : aheadX_), y - y_ - (held_ ? 0 : aheadY_), kTravel, now);
    }
    // A button or the wheel (`first`: the message's wParam).
    void Pressed(uint32_t message, uint32_t first, uint64_t now)
    {
        if (!open_ || waiting_.size() >= 32) return;
        if (!held_ && !travel_ && waiting_.empty()) Since(now);
        waiting_.push_back({message, first, uint32_t(now), 0, 0});
    }
    // A frame ends here, after its messages. `cursor`: where Windows has the cursor, if it is in the window.
    template<class Send> void Frame(bool cursor, int32_t x, int32_t y, uint64_t now, Send&& send)
    {
        if (!open_) return;
        ++frames_;
        // Not over the window: it is another program's mouse now.
        if (!cursor) { Forget(); return; }
        const bool went = x != cursorX_ || y != cursorY_;
        cursorX_ = x;
        cursorY_ = y;
        if (!held_) {
            if ((travel_ < kTravel && waiting_.empty()) || now - since_ < kPatienceMs || frames_ < kPatienceFrames) return;
            held_ = true;
            Place(x_ + aheadX_, y_ + aheadY_);
            moved_ = true;
        }
        // The cursor does move: only its messages are missing.
        if (went) { Place(x, y); moved_ = true; }
        const auto say = [&](uint32_t message, uint32_t first) { send(Input{message, first, uint32_t(now), X(), Y()}); };
        if (moved_) say(kMouseMove, 0);
        moved_ = false;
        for (const Input& one : waiting_) say(one.message, one.first);
        waiting_.clear();
    }

private:
    void Since(uint64_t now) noexcept { since_ = now; frames_ = 0; }
    void Forget() noexcept { travel_ = 0; aheadX_ = aheadY_ = 0; waiting_.clear(); }
    void Trust() noexcept
    {
        travel_ = 0;
        aheadX_ = aheadY_ = 0;
        if (held_) waiting_.clear();
        held_ = false;
    }
    void Place(double x, double y) noexcept
    {
        x_ = std::clamp(x, 0., double(kInputScale - 1));
        y_ = std::clamp(y, 0., double(kInputScale - 1));
    }
    std::vector<Input> waiting_;
    double x_ = 0, y_ = 0, aheadX_ = 0, aheadY_ = 0;
    int32_t startX_ = 0, startY_ = 0, seenX_ = 0, seenY_ = 0, cursorX_ = 0, cursorY_ = 0;
    uint64_t since_ = 0;
    uint32_t frames_ = 0;
    int travel_ = 0;
    bool open_ = false, held_ = false, seen_ = false, moved_ = false;
};
}
