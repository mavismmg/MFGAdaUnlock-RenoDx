#pragma once

// One record per relevant draw group, full-screen operation or transfer, in execution
// order. Ids are opaque and never dereferenced. There is no lifetime or synchronization
// permission in a graph result. The observers still have to establish both.
#include "scene_feed/live_policy.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace scene_feed::graph
{
using Id = uintptr_t;
inline constexpr uint32_t kReads = 24, kWrites = 8, kSteps = 384, kFrontier = 96;
enum class Kind : uint8_t { Geometry, Pixel, Compute, Copy, Resolve, Clear };

struct Step
{
    Id read[kReads]{}, write[kWrites]{};
    Id pipeline = 0, depth = 0;
    uint64_t shape = 0;
    uint8_t reads = 0, writes = 0;
    Kind kind = Kind::Geometry;
    bool temporal = false, clipped = false, preserves = false;

    // Only a picture last written on a previous frame may serve as history.
    uint32_t historical = 0;
    void Read(Id id, bool fromHistory = false) noexcept
    {
        if (!id) return;
        uint32_t i = 0;
        while (i < reads && read[i] != id) ++i;
        if (i == kReads) { clipped = true; return; }
        if (i == reads) read[reads++] = id;
        if (fromHistory) historical |= 1u << i;
    }
    void Write(Id id) noexcept
    {
        if (!id) return;
        for (unsigned i = 0; i < writes; ++i) if (write[i] == id) return;
        if (writes < kWrites) write[writes++] = id;
        else clipped = true;
    }
};

inline uint64_t Mix(uint64_t hash, uint64_t value) noexcept
{
    return (hash ^ value) * 1099511628211ull;
}

// Hash roles, view formats and relative scale, never pointers or absolute resolution.
// Used for fast revalidation only. A new shader, resource or session still needs evidence.
template<class R, class W>
inline Step Describe(bool compute, Id pipeline, const R* reads, uint32_t rc, const W* writes, uint32_t wc) noexcept
{
    Step step;
    step.kind = compute ? Kind::Compute : Kind::Pixel;
    step.pipeline = pipeline;
    uint64_t shape = Mix(Mix(Mix(1469598103934665603ull, compute), rc), wc);
    bool history = false, current = false;
    for (uint32_t i = 0; i < rc; ++i) {
        const auto& r = reads[i];
        const bool prior = !r.drawn && r.drawnBefore && live_policy::PictureFormat(r.format);
        step.Read(r.id, prior);
        current |= r.drawn;
        history |= prior;
        shape = Mix(shape, uint32_t(r.format));
        shape = Mix(shape, !wc ? 0 : (r.width == writes[0].width && r.height == writes[0].height ? 1 : 2));
        shape = Mix(shape, prior ? 1 : 0);
    }
    for (uint32_t i = 0; i < wc; ++i) {
        step.Write(writes[i].id);
        shape = Mix(shape, uint32_t(writes[i].format));
    }
    step.temporal = history && current;
    step.shape = shape;
    return step;
}

struct Candidate
{
    Id resource = 0;
    uint64_t key = 0;
    bool motion = false;
    uint32_t draws = 0, rank = 0;
};

// Track only exact whole-image copies after the selected pass. An overwritten
// texture, or a previous-frame texture unrelated to the pass, is not history.
struct Outputs
{
    Id textures[kReads]{};
    uint32_t count = 0;
    bool Has(Id id) const noexcept
    {
        for (uint32_t i = 0; i < count; ++i) if (textures[i] == id) return true;
        return false;
    }
    bool Feeds(const Step& step) const noexcept
    {
        for (uint32_t i = 0; i < step.reads; ++i)
            if ((step.historical & (1u << i)) && Has(step.read[i])) return true;
        return false;
    }
    void Follow(const Step& step, bool origin) noexcept
    {
        const bool inherit = origin || ((step.kind == Kind::Copy || step.kind == Kind::Resolve)
            && step.reads == 1 && Has(step.read[0]));
        for (uint32_t i = 0; i < step.writes; ++i) {
            const auto id = step.write[i];
            for (uint32_t j = 0; j < count; ++j) if (textures[j] == id) {
                textures[j] = textures[--count];
                break;
            }
            if (inherit && count < kReads) textures[count++] = id;
        }
    }
};

struct Evidence
{
    uint64_t key = 0;
    uint32_t score = 0;
    bool tied = false;
    void Consider(uint64_t candidate, uint32_t value) noexcept
    {
        if (!candidate || !value) return;
        if (value > score) { key = candidate; score = value; tied = false; }
        else if (value == score && key != candidate) tied = true;
    }
    uint64_t Winner() const noexcept { return tied ? 0 : key; }
};

struct Result
{
    Evidence depth, motion;
    Outputs outputs;
    bool HasLinks(bool vectors) const noexcept { return (vectors ? motion : depth).score != 0; }
    Id pipeline = 0;
    uint64_t shape = 0, passMotion = 0;
    uint32_t displayedSlot = kWrites;
    uint32_t visited = 0, temporal = 0;
    // Preserve all contributing candidates for a visual tie-break. A view
    // outside a complete path to the displayed image cannot win this test.
    std::array<uint64_t,kFrontier> linked{};
    uint32_t linkedCount = 0;
    bool Linked(uint64_t key) const noexcept
    {
        for (uint32_t i = 0; i < linkedCount; ++i) if (linked[i] == key) return true;
        return false;
    }
    bool incomplete = false;
};

// An unsuccessful visual audit is negative evidence about one resource generation.
// Give other live candidates a chance even when their nominal format rank is lower.
class Feedback
{
    struct Entry { uint64_t key = 0, until = 0; };
    std::array<Entry, 8> rejected_{};
    uint64_t proven_ = 0, depth_ = 0, depthUntil_ = 0, motionUntil_ = 0;
    uint32_t next_ = 0;
public:
    void Observe(uint64_t key, bool accepted, uint64_t frame) noexcept
    {
        if (!key) return;
        if (accepted) {
            proven_ = key;
            motionUntil_ = frame + 240;
            for (auto& e : rejected_) if (e.key == key) e = {};
        } else {
            if (key == proven_) proven_ = 0;
            for (auto& e : rejected_) if (e.key == key) { e.until = frame + 120; return; }
            rejected_[next_++ % rejected_.size()] = {key, frame + 120};
        }
    }
    bool Rejected(uint64_t key, uint64_t frame) const noexcept
    {
        for (const auto& e : rejected_) if (e.key == key && frame < e.until) return true;
        return false;
    }

    void Depth(uint64_t key, uint64_t frame) noexcept { depth_ = key; depthUntil_ = frame + 240; }
    uint64_t Verified(bool motion, uint64_t frame) const noexcept
    {
        if (motion) return frame < motionUntil_ ? proven_ : 0;
        return frame < depthUntil_ ? depth_ : 0;
    }
};

class Trace
{
    std::vector<Step> steps_;
    bool incomplete_ = false;
public:
    void Reset() noexcept { steps_.clear(); incomplete_ = false; }
    void Invalidate() noexcept { incomplete_ = true; }
    bool Incomplete() const noexcept { return incomplete_; }
    size_t Size() const noexcept { return steps_.size(); }
    void Record(const Step& step) noexcept
    {
        if (!step.writes || incomplete_) return;
        // A render thread may rebind the same MRTs for every mesh. Consecutive
        // draws with no sampled dependencies contribute one geometry edge.
        // Never collapse a read, a discard, a clipped observation, or a history.
        const auto geometry = [](const Step& s) {
            return s.preserves && s.depth && !s.reads && !s.temporal && !s.clipped
                && (s.kind == Kind::Geometry || s.kind == Kind::Pixel);
        };
        if (!steps_.empty() && geometry(step)) {
            const auto& last = steps_.back();
            if (geometry(last) && last.depth == step.depth && last.writes == step.writes
                && std::equal(step.write, step.write + step.writes, last.write)) return;
        }
        if (steps_.size() >= kSteps) { incomplete_ = true; return; }
        try { steps_.push_back(step); } catch (...) { incomplete_ = true; }
    }
    void Transfer(Id dst, Id src, Kind kind = Kind::Copy) noexcept
    {
        if (!dst || dst == src) return;
        Step step;
        step.kind = kind;
        step.Read(src);
        step.Write(dst);
        Record(step);
    }
    void Append(const Trace& list) noexcept
    {
        if (list.incomplete_ || &list == this) { Invalidate(); return; }
        for (const Step& step : list.steps_) Record(step);
    }

    // Follow the latest writer of each version. A clear or replacement kills the old
    // value. Blended draws and geometry accumulate over a previous writer.
    Result Resolve(Id displayed, const Candidate* pool, size_t count, const Feedback& feedback, uint64_t frame) const noexcept
    {
        Result out;
        if (!displayed || incomplete_ || count > kFrontier || (count && !pool)) {
            out.incomplete = true;
            return out;
        }
        Id front[kFrontier]{displayed};
        uint32_t size = 1;
        uint32_t scores[kFrontier]{};
        const Step* selected = nullptr;
        auto invalid = [] { Result failed; failed.incomplete = true; return failed; };
        for (auto pos = steps_.rbegin(); pos != steps_.rend() && size; ++pos) {
            const Step& s = *pos;
            uint32_t linkedWrites = 0, slot = kWrites;
            for (uint32_t w = 0; w < s.writes; ++w)
                for (uint32_t i = 0; i < size; ++i) if (s.write[w] == front[i]) {
                    ++linkedWrites;
                    slot = w;
                    if (!s.preserves) front[i] = front[--size];
                    break;
                }
            if (!linkedWrites) continue;
            if (s.clipped) return invalid();
            ++out.visited;
            Evidence local;
            for (size_t i = 0; i < count; ++i) {
                const auto& c = pool[i];
                if (!c.draws || !c.resource || !c.key || (c.motion && feedback.Rejected(c.key, frame))) continue;
                bool reads = false;
                for (uint32_t r = 0; r < s.reads; ++r) reads |= s.read[r] == c.resource;
                if (!c.motion && c.resource == s.depth)
                    scores[i] = (std::max)(scores[i], 45u);
                if (!reads) continue;
                const uint32_t value = (s.temporal ? 100u : 30u) + (c.motion && feedback.Verified(true,frame) == c.key ? 20u : 0u);
                scores[i] = (std::max)(scores[i], value);
                if (c.motion) local.Consider(c.key, value);
            }
            if (s.temporal && local.Winner() && s.pipeline) {
                if (++out.temporal == 1) {
                    out.pipeline = s.pipeline;
                    selected = &s;
                    out.shape = s.shape;
                    out.passMotion = local.Winner();
                    if (linkedWrites == 1) out.displayedSlot = slot;
                }
            }
            for (uint32_t r = 0; r < s.reads; ++r) {
                uint32_t i = 0;
                while (i < size && front[i] != s.read[r]) ++i;
                if (i != size) continue;
                if (size == kFrontier) return invalid();
                front[size++] = s.read[r];
            }
        }
        for (size_t i = 0; i < count; ++i) if (scores[i]) {
            out.linked[out.linkedCount++] = pool[i].key;
            if (!pool[i].motion && feedback.Verified(false,frame) == pool[i].key) scores[i] += 80;
            (pool[i].motion ? out.motion : out.depth).Consider(pool[i].key, scores[i]);
        }
        // Repeated submissions of the same pipeline or multiple plausible temporal stages
        // cannot identify a unique substitution point.
        if (out.temporal != 1 || out.motion.Winner() != out.passMotion || out.displayedSlot == kWrites)
            out.pipeline = 0;
        if (out.pipeline) {
            unsigned calls = 0;
            bool follow = false;
            for (const auto& s : steps_) {
                if (s.pipeline == out.pipeline && s.shape == out.shape) ++calls;
                if (&s == selected) follow = true;
                if (follow) out.outputs.Follow(s, &s == selected);
            }
            if (calls != 1) out.pipeline = 0;
        }
        return out;
    }
};

class Discovery
{
    struct Stable
    {
        uint64_t key = 0;
        uint32_t streak = 0;
        void Vote(uint64_t next) noexcept
        {
            streak = next == key && key ? (std::min)(streak + 1, 8u) : (next ? 1u : 0u);
            key = next;
        }
        uint64_t Pick() const noexcept { return streak >= 2 ? key : 0; }
    } depth_, motion_, pipeline_;
    uint64_t shape_ = 0;
public:
    Trace trace;
    Feedback feedback;
    Result last;
    void Finish(Id displayed, const Candidate* pool, size_t count, uint64_t frame) noexcept
    {
        const auto previousSlot = last.displayedSlot;
        last = trace.Resolve(displayed, pool, count, feedback, frame);
        trace.Reset();
        depth_.Vote(last.depth.Winner());
        motion_.Vote(last.motion.Winner());
        if (shape_ != last.shape || previousSlot != last.displayedSlot) pipeline_ = {};
        shape_ = last.shape;
        pipeline_.Vote(last.pipeline);
    }
    uint64_t Preferred(bool motion, uint64_t frame) const noexcept
    {
        const auto key = feedback.Verified(motion,frame);
        if (key && (!last.HasLinks(motion) || last.Linked(key))) return key;
        return motion ? motion_.Pick() : depth_.Pick();
    }
    // A bounded extra camera and velocity image. Rotate through all viable
    // candidates if a pair stays ambiguous. Pause after a confirmed match.
    uint64_t Alternative(const Candidate* pool, size_t count, bool motion, uint64_t main, uint64_t frame) const noexcept
    {
        if (!main || feedback.Verified(motion,frame) == main || !pool || count > kFrontier) return 0;
        // Allow a full warm-up, then sample one alternative in bounded bursts.
        // Inconclusive scenes must not cost a second pair of full copies forever.
        if (frame >= 64 && frame % 64 >= 24) return 0;
        uint64_t choices[kFrontier]{};
        uint32_t n = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto& c = pool[i];
            if (!c.key || c.motion != motion || c.key == main || !c.draws || !c.resource
                || (!motion && c.draws < live_policy::kMinSceneDraws) || (motion && feedback.Rejected(c.key,frame))
                || (last.HasLinks(motion) && !last.Linked(c.key))) continue;
            uint32_t pos = n;
            while (pos && choices[pos-1] > c.key) { choices[pos] = choices[pos-1]; --pos; }
            choices[pos] = c.key;
            ++n;
        }
        return n ? choices[(frame / 64) % n] : 0;
    }
    uint64_t Depth() const noexcept { return depth_.Pick(); }
    uint64_t Motion() const noexcept { return motion_.Pick(); }
    uint64_t Layout() const noexcept { return pipeline_.Pick() ? shape_ : 0; }
    bool Accepts(const Step& candidate, uint64_t depth, uint64_t motion) const noexcept
    {
        return candidate.temporal && !candidate.clipped && candidate.pipeline && pipeline_.Pick() == candidate.pipeline
            && candidate.shape == shape_ && last.outputs.Feeds(candidate)
            && depth && depth == Depth() && motion && motion == Motion();
    }
};
}
