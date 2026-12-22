#pragma once
// gameprofile.4 (V1.8.1): Creation Engine's own dynamic resolution and camera offset, told by their shape. No API, no
// memory of the game's: the bytes and values are handed in, so tests/scene_feed/live_policy_tests.cpp covers all of it.
//
// The engine (Fallout 4 1.11.240, 22 Dec 2026) draws its scene into the top left part of full-size targets, by a width
// and a height ratio its render target manager holds. More than forty of its render functions read them. On PC they stay
// at 1. Beside them is an override: above 0 it is both ratios from the next frame on. Nothing on PC stretches the part
// over the screen again, which is where DLSS comes in: the anti-aliasing pass draws straight to the back buffer, and the
// interface after it at full size.
//
// Its camera offset is Halton (2, 3), eight frames long, in clip units of the screen's size: a pair of floats in the
// executable's data that no other pair looks like for a few frames running.
#include "scene_feed/live_policy.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace scene_feed::creation_policy
{
// gameprofile.7: the frame rate the engine's physics are made for (Havok's step, fMaxTime 1/60 in its settings). Above it
// the game moves too fast.
inline constexpr uint32_t kPhysicsFps = 60;

inline int32_t Word(const uint8_t* at) noexcept
{
    int32_t value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
}

// The end of the engine's ratio update, where the override is taken:
//     movss xmm1,[r10+override]; xorps xmm0,xmm0; comiss xmm1,xmm0; jbe ..; minss xmm1,xmm3;
//     movss [r10+width],xmm1; movss [r10+height],xmm1
struct RatioCode
{
    size_t at = 0;                 // where it is in the code handed in
    uint32_t override_ = 0, width = 0, height = 0;   // offsets in the engine's object
};
// How many places have it; `out` is the first. Anything but one is no answer.
inline uint32_t FindRatioCode(const uint8_t* code, size_t size, RatioCode& out) noexcept
{
    static constexpr uint8_t kLoad[] = {0xF3, 0x41, 0x0F, 0x10, 0x8A}, kTest[] = {0x0F, 0x57, 0xC0, 0x0F, 0x2F, 0xC8, 0x76},
        kLimit[] = {0xF3, 0x0F, 0x5D, 0xCB}, kStore[] = {0xF3, 0x41, 0x0F, 0x11, 0x8A};
    constexpr size_t kLength = 39;
    uint32_t found = 0;
    if (!code || size < kLength) return 0;
    for (size_t at = 0; at + kLength <= size; ++at) {
        const uint8_t* const p = code + at;
        if (p[0] != 0xF3 || p[4] != 0x8A || std::memcmp(p, kLoad, sizeof(kLoad)) || std::memcmp(p + 9, kTest, sizeof(kTest))
            || std::memcmp(p + 17, kLimit, sizeof(kLimit)) || std::memcmp(p + 21, kStore, sizeof(kStore))
            || std::memcmp(p + 30, kStore, sizeof(kStore))) continue;
        const int32_t from = Word(p + 5), width = Word(p + 26), height = Word(p + 35);
        // The three are fields of one object, close together.
        if (width <= 0 || height != width + 4 || from <= height || from - width > 0x80) continue;
        if (++found == 1) out = RatioCode{at, uint32_t(from), uint32_t(width), uint32_t(height)};
    }
    return found;
}

// The calls (E8) of the code at `target`: how many, and where the first one is.
inline uint32_t FindCalls(const uint8_t* code, size_t size, size_t target, size_t& first) noexcept
{
    uint32_t found = 0;
    for (size_t at = 0; code && at + 5 <= size; ++at)
        if (code[at] == 0xE8 && int64_t(at) + 5 + Word(code + at + 1) == int64_t(target) && ++found == 1) first = at;
    return found;
}

// The object a call is made on: the last "lea rcx,[rip+..]" in the 320 bytes before it, as an offset from the code's
// start (the object is outside it). False: there is none.
inline bool ObjectOfCall(const uint8_t* code, size_t call, int64_t& object) noexcept
{
    for (size_t back = 7; code && back <= 320 && back <= call; ++back) {
        const uint8_t* const p = code + call - back;
        if (p[0] != 0x48 || p[1] != 0x8D || p[2] != 0x0D) continue;
        object = int64_t(call - back) + 7 + Word(p + 3);
        return true;
    }
    return false;
}

// The engine's ratios as they stand: what a found object has to hold before anything is written to it.
inline bool RatiosPlausible(float width, float height, float over) noexcept
{
    return width >= 0.05f && width <= 1.0f && height >= 0.05f && height <= 1.0f && over == 0.0f;
}

// gameprofile.5: the engine renders at the ratio's size rounded to the nearest 8 pixels each way, and sets its scene's
// viewport a hundred-thousandth less, cut to whole pixels: 1280x720 is drawn as 1279x719 and shown as 1280x720.
inline constexpr uint32_t kStep = 8;
inline float WholePart(float drawn) noexcept
{
    const float whole = std::round(drawn / float(kStep)) * float(kStep);
    return whole > drawn && whole - drawn <= 1.0f ? whole : drawn;
}
// gameprofile.6: the whole part a viewport or scissor was cut from, a pixel less each way: from the target's corner, and a
// part PartScale would pick on this screen. What the scene's passes leave undrawn there keeps an old picture, which its
// full-size passes and DLSS then read: a bright line 2 to 4 pixels wide along the right and bottom of the screen
// (Fallout 4, 22 Dec 2026). False: any other, which stays as the game set it.
inline bool WholeView(float left, float top, float width, float height, uint32_t screenWidth, uint32_t screenHeight,
    float& wholeWidth, float& wholeHeight) noexcept
{
    if (left != 0.0f || top != 0.0f || !screenWidth || !screenHeight) return false;
    if (!(width >= 1.0f && width < float(screenWidth)) || !(height >= 1.0f && height < float(screenHeight))) return false;
    const float w = WholePart(width), h = WholePart(height);
    if (!(w > width) || !(h > height) || !(w < float(screenWidth)) || uint64_t(w) * 3 < screenWidth
        || uint64_t(w) * screenHeight != uint64_t(h) * screenWidth)
        return false;
    wholeWidth = w;
    wholeHeight = h;
    return true;
}
// The ratio nearest `scale` at which both sides come out whole and of the screen's own shape, from a third of the screen
// on (less is not taken by DLSS). Any other leaves a part of another shape: 0.58 of 3840x2160 is 2224x1256. 0: the
// screen has none.
inline double PartScale(double scale, uint32_t width, uint32_t height) noexcept
{
    if (!(scale > 0.0) || !(scale < 1.0) || !width || !height) return 0.0;
    double best = 0.0, off = 0.0;
    for (uint32_t w = kStep; w < width; w += kStep) {
        const uint64_t across = uint64_t(w) * height;
        if (uint64_t(w) * 3 < width || across % width || (across / width) % kStep) continue;
        const double away = std::fabs(double(w) - scale * double(width));
        if (best == 0.0 || away <= off) {
            best = double(w) / double(width);
            off = away;
        }
    }
    return best;
}

// The offset of one frame of the cycle (1 to kOffsetFrames), in clip units.
inline constexpr uint32_t kOffsetFrames = 8;
inline void OffsetAt(uint32_t index, uint32_t width, uint32_t height, float& x, float& y) noexcept
{
    x = width ? (live_policy::Halton(index, 2) - 0.5f) * 2.0f / float(width) : 0.0f;
    y = height ? (live_policy::Halton(index, 3) - 0.5f) * 2.0f / float(height) : 0.0f;
}
// Which frame of the cycle a pair is, or 0. Neighbouring values are 1/4 of a pixel or more apart in one of the two.
inline uint32_t OffsetIndex(float x, float y, uint32_t width, uint32_t height) noexcept
{
    if (!width || !height || !std::isfinite(x) || !std::isfinite(y)) return 0;
    for (uint32_t index = 1; index <= kOffsetFrames; ++index) {
        float wantedX = 0.0f, wantedY = 0.0f;
        OffsetAt(index, width, height, wantedX, wantedY);
        if (std::fabs(x - wantedX) * float(width) < 0.004f && std::fabs(y - wantedY) * float(height) < 0.004f) return index;
    }
    return 0;
}

// Looks for the pair in a block of floats over several looks, each at another frame. A place counts while every look
// finds a frame of the cycle there (or 0, 0: the engine's anti-aliasing is off for a menu); the one that showed three
// different frames in four looks or more is it, when it is the only one.
struct OffsetHunt
{
    static constexpr uint32_t kPlaces = 256, kLooks = 4, kDifferent = 3, kMost = 400;
    size_t place[kPlaces]{};
    uint32_t seen[kPlaces]{}, hits[kPlaces]{};   // `seen`: a bit per frame of the cycle
    uint32_t count = 0, looks = 0;

    void Restart() noexcept { *this = OffsetHunt{}; }
    // True when `found` is it. Never more than one full look: once places are known only they are read.
    bool Look(const float* data, size_t floats, uint32_t width, uint32_t height, size_t& found) noexcept
    {
        if (!data || floats < 2 || !width || !height) return false;
        if (!count) {
            for (size_t at = 0; at + 1 < floats && count < kPlaces; ++at) {
                const float y = data[at + 1];
                // Half a pixel at most, and never quite none: passes nearly every place over at one look.
                if (!(std::fabs(y) * float(height) <= 1.01f) || !(std::fabs(y) * float(height) >= 0.05f)) continue;
                const uint32_t index = OffsetIndex(data[at], y, width, height);
                if (!index) continue;
                place[count] = at;
                seen[count] = 1u << index;
                hits[count++] = 1;
            }
            looks = count ? 1 : 0;
            return false;
        }
        ++looks;
        uint32_t kept = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const float x = data[place[i]], y = data[place[i] + 1];
            const uint32_t index = OffsetIndex(x, y, width, height);
            if (!index && (x != 0.0f || y != 0.0f)) continue;
            place[kept] = place[i];
            seen[kept] = seen[i] | (index ? 1u << index : 0u);
            hits[kept++] = hits[i] + (index ? 1u : 0u);
        }
        count = kept;
        uint32_t good = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t different = 0;
            for (uint32_t bits = seen[i]; bits; bits &= bits - 1) ++different;
            if (hits[i] >= kLooks && different >= kDifferent && ++good == 1) found = place[i];
        }
        if (good == 1) return true;
        if (looks >= kMost) Restart();
        return false;
    }
};
}
