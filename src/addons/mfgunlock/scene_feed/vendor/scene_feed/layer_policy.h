#pragma once

#include <array>
#include <cstdint>
#include <cmath>
#include <dxgiformat.h>

namespace scene_feed::layers
{
// Only identical, single-sample, full-size display images are comparable.
// The two APIs may expose the same storage through their linear or sRGB view.
inline DXGI_FORMAT Storage(DXGI_FORMAT f) noexcept
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: return f;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
template<class Viewport> bool Full(const Viewport& v, uint32_t w, uint32_t h) noexcept
{
    return w && h && std::fabs(v.TopLeftX) < 0.01f && std::fabs(v.TopLeftY) < 0.01f
        && std::fabs(v.Width - float(w)) < 0.01f && std::fabs(v.Height - float(h)) < 0.01f;
}

enum class Draw : uint8_t { Unknown, Opaque, Alpha };
enum class Step : uint8_t { Ignore, Save, Continue, Cancel };
struct Sequence
{
    uintptr_t target = 0;
    uint32_t draws = 0;
    bool scene = false, saved = false;
    void Clear() noexcept { *this = {}; }
    void Scene(uintptr_t id) noexcept { *this = {}; target = id; scene = id != 0; }
    Step Observe(uintptr_t id, Draw kind, uint32_t vertices, uint32_t instances) noexcept
    {
        if (!id || !vertices || !instances) return Step::Ignore;
        if (kind == Draw::Opaque && instances == 1 && (vertices == 3 || vertices == 4 || vertices == 6)) {
            Scene(id);
            return Step::Cancel;
        }
        if (kind != Draw::Alpha || vertices < 6 || vertices % 3 || !scene || id != target) {
            Clear();
            return Step::Cancel;
        }
        return ++draws == 1 ? Step::Save : Step::Continue;
    }
    bool Complete(uintptr_t id) const noexcept { return id && id == target && scene && saved && draws; }
};

inline constexpr uint32_t kColumns = 128, kRows = 72, kPoints = kColumns * kRows;
// One 32-bit word per sample. The top bit marks a difference between
// the clean and final RGB. The low byte is the pre-overlay brightness.
class Proof
{
    std::array<uint32_t,kPoints> previous_{};
    uint32_t good_ = 0;
    bool have_ = false;
    uint64_t last_ = 0;
public:
    void Reset() noexcept { good_ = 0; have_ = false; last_ = 0; }
    bool Ready(uint64_t frame) const noexcept { return good_ >= 3 && frame >= last_ && frame - last_ <= 12; }
    bool Count(uint32_t changed, uint32_t common, uint32_t previous, uint32_t moving, uint64_t frame) noexcept
    {
        if (!frame || frame <= last_) return false;
        if (changed > kPoints || previous > kPoints || common > changed || common > previous
            || changed + previous - common > kPoints || moving > kPoints - (changed + previous - common)) {
            Reset();
            return false;
        }
        if (frame - last_ > 12) Reset();
        const bool sparse = changed >= 3 && changed * 4 < kPoints;
        const bool stays = sparse && have_ && common * 3 >= previous + changed;
        if (!sparse || !stays) good_ = 0;
        else if (moving >= kPoints / 40 && good_ < 4) ++good_;
        have_ = sparse;
        last_ = frame;
        return Ready(frame);
    }
    bool Add(const uint32_t* samples, uint64_t frame) noexcept
    {
        if (!samples || !frame || frame <= last_) return false;
        if (frame - last_ > 12) Reset();
        uint32_t changed = 0, common = 0, previous = 0, moving = 0;
        for (uint32_t i = 0; i < kPoints; ++i) {
            const auto p = previous_[i], s = samples[i];
            const bool before = (p >> 31) != 0, now = (s >> 31) != 0;
            previous += before;
            changed += now;
            common += before && now;
            moving += !before && !now && std::abs(int(p & 255u) - int(s & 255u)) >= 8;
            previous_[i] = s;
        }
        return Count(changed,common,previous,moving,frame);
    }
};
}
