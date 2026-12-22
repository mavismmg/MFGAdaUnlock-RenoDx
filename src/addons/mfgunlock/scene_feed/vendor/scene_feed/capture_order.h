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

// Where a resource's memory is, as it was made (V1.8.1): its heap and the bytes it takes there, or its own when it was
// committed: no aliasing barrier takes that, not even one that names no texture at all. An aliasing barrier that names only the texture coming in ("anything could have been here", what
// Unreal Engine 5's transient allocator records) takes the contents of what shares its memory, and nothing else's.
struct Placement
{
    const void* heap = nullptr;   // an identity; the resource keeps its heap alive
    uint64_t offset = 0, bytes = 0;
    bool own = false;
    bool Known() const noexcept { return own || (heap && bytes); }
    bool operator==(const Placement&) const = default;
};
// Both places are known and share no byte. False says nothing: unknown memory may be anyone's.
inline bool Apart(const Placement& a, const Placement& b) noexcept
{
    if (a.own || b.own) return true;
    return a.Known() && b.Known()
        && (a.heap != b.heap || (a.offset < b.offset ? b.offset - a.offset >= a.bytes : a.offset - b.offset >= b.bytes));
}

inline constexpr uint32_t kQueues = 16, kFences = 64, kInvalid = UINT32_MAX;
struct Ticket { uint32_t queue = kInvalid; uint64_t value = 0; };

// Why a fence says nothing about the order of the queues any more.
enum class Refusal : uint32_t { eNone, eRewound, eTwoQueues, eElsewhere, eCpu, eNoQueue };
inline const char* RefusalName(Refusal why) noexcept
{
    switch (why) {
    case Refusal::eRewound: return "it already had that value when first seen";
    case Refusal::eTwoQueues: return "signalled by two queues";
    case Refusal::eElsewhere: return "signalled where the observer does not see it";
    case Refusal::eCpu: return "signalled by the CPU";
    case Refusal::eNoQueue: return "signalled by a queue past the ones followed";
    default: return "-";
    }
}

// Queue and fence indices refer to strong identities held by the observer for
// this attachment. Track only observed, successful, monotonically increasing
// signals with a single producer. Cross-queue visibility is never inferred from
// CPU submission order, frame counters or GetCompletedValue alone.
class Order
{
public:
    using Clock = std::array<uint64_t, kQueues>;
    static constexpr uint32_t kMarks = 16;
    // What a signal going onto a queue now stands for (Here).
    struct Point { uint32_t queue = kInvalid; Clock seen{}; };
private:
    // V1.8.1: a queue's last signals of a fence, since the other queue may be told to wait for one that is not the
    // latest any more, and its waits for a value not signalled yet, which count once that signal is seen.
    struct Mark { uint64_t value = 0; Clock seen{}; };
    struct Timeline { std::array<Mark, kMarks> marks{}; uint64_t value = 0; uint32_t writer = kInvalid, next = 0; Refusal refused = Refusal::eNone; };
    struct Waiting { uint32_t reader = kInvalid, fence = kInvalid; uint64_t value = 0; };
    std::array<Waiting, 16> waiting_{};
    uint32_t waitingNext_ = 0;
    std::array<Clock, kQueues> clocks_{};
    std::array<Timeline, kFences> fences_{};
    std::array<uint32_t, kQueues> active_{};
    // ExecuteCommandLists may be entered by different CPU threads at once.
    // The order of entry is then insufficient to reconstruct resource state.
    Clock disputedThrough_{};
    // The calls inside ExecuteCommandLists now, by queue, oldest first. `more`: one did not fit, so any may be inside.
    struct Open { std::array<uint64_t, 8> values{}; uint32_t count = 0; bool more = false; };
    std::array<Open, kQueues> open_{};
    // The latest signal kept that has run once the fence reads `value`. Values only rise, on one queue, so every signal
    // up to that value has. A value past the last signal is none's yet (Await).
    const Mark* Find(uint32_t f, uint64_t value) const noexcept
    {
        if (f >= kFences || !value || fences_[f].refused != Refusal::eNone || value > fences_[f].value) return nullptr;
        const Mark* best = nullptr;
        for (const Mark& mark : fences_[f].marks)
            if (mark.value && mark.value <= value && (!best || mark.value > best->value)) best = &mark;
        return best;
    }
    void Join(uint32_t reader, const Clock& seen) noexcept
    {
        for (uint32_t i = 0; i < kQueues; ++i) clocks_[reader][i] = (std::max)(clocks_[reader][i], seen[i]);
    }
public:
    // In place: the whole of it is too large for a temporary on a game's thread.
    void Reset() noexcept
    {
        clocks_ = {};
        for (auto& line : fences_) line = {};
        active_ = {};
        disputedThrough_ = {};
        open_ = {};
        waiting_ = {};
        waitingNext_ = 0;
    }
    uint32_t Refused() const noexcept
    {
        uint32_t count = 0;
        for (const auto& line : fences_) count += line.refused != Refusal::eNone;
        return count;
    }
    Refusal Why(uint32_t f) const noexcept { return f < kFences ? fences_[f].refused : Refusal::eNone; }
    Ticket Begin(uint32_t q) noexcept
    {
        if (q >= kQueues) return {};
        const uint64_t next = ++clocks_[q][q];
        if (++active_[q] > 1) disputedThrough_[q] = next;
        Open& open = open_[q];
        if (open.count < open.values.size()) open.values[open.count++] = next;
        else open.more = true;
        return {q, next};
    }
    void Complete(Ticket t) noexcept
    {
        if (t.queue >= kQueues || !active_[t.queue]) return;
        Open& open = open_[t.queue];
        if (!--active_[t.queue]) { open = {}; return; }
        for (uint32_t i = 0; i < open.count; ++i) {
            if (open.values[i] != t.value) continue;
            for (--open.count; i < open.count; ++i) open.values[i] = open.values[i + 1];
            break;
        }
    }
    // Whether a call numbered from..to on the queue is still inside ExecuteCommandLists.
    bool Inside(uint32_t q, uint64_t from, uint64_t to) const noexcept
    {
        if (q >= kQueues || open_[q].more) return true;
        for (uint32_t i = 0; i < open_[q].count; ++i)
            if (open_[q].values[i] >= from && open_[q].values[i] <= to) return true;
        return false;
    }
    // V1.8.1: what `reader` runs from now on comes after the calls from..producer. On one queue a call that has returned
    // precedes one that goes in later, whatever other calls overlapped either; between queues a fence says so, and one is
    // followed only when no call of the producer's queue was inside. Reliable() instead disputes every earlier call of
    // the queue once two overlap, which is right for a whole frame's order and far too much for one texture.
    bool Follows(uint32_t reader, Ticket producer, uint64_t from) const noexcept
    {
        return reader < kQueues && producer.queue < kQueues && producer.value
            && clocks_[reader][producer.queue] >= producer.value && !Inside(producer.queue, from, producer.value);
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
    // V1.8.1: what a signal going onto the queue now stands for: every call that has returned, and what those came
    // after. A call of another thread's still inside may go in before the signal or after it (a frame generator submits
    // beside the game all the time), so it and the ones after it are not counted. One such overlap used to refuse the
    // fence for the rest of the session.
    Point Here(uint32_t q) const noexcept
    {
        Point point;
        if (q >= kQueues) return point;
        point.queue = q;
        point.seen = clocks_[q];
        if (open_[q].more) point.seen[q] = 0;
        else if (open_[q].count) point.seen[q] = open_[q].values[0] - 1;
        return point;
    }
    Ticket Snapshot(uint32_t q) const noexcept
    {
        if (q >= kQueues || active_[q]) return {};
        return {q,clocks_[q][q]};
    }
    bool Published(uint32_t f, uint64_t value) const noexcept
    {
        return Find(f, value) != nullptr;
    }
    void Reject(uint32_t f, Refusal why = Refusal::eCpu) noexcept
    {
        if (f >= kFences || fences_[f].refused != Refusal::eNone) return;
        fences_[f].refused = why;
        // A CPU signal or fence rewind may also satisfy an already queued wait.
        // Keep local ordering but require fresh evidence for dependent queues.
        for (uint32_t i = 0; i < kQueues; ++i)
            for (uint32_t j = 0; j < kQueues; ++j) if (i != j) clocks_[i][j] = 0;
        for (auto& other : fences_) other.marks = {};
        for (auto& wait : waiting_) if (wait.fence == f) wait = {};
    }
    // `at`: Here(queue) from before the call, `completed`: what the fence read then. False: the fence is refused.
    // A value the queue has already given the fence is no news and does no harm: the marks keep the first time each value
    // was reached, and whatever waits for one comes after that, however often it is given again. It happens without the
    // game doing it: a layer over the queue may pass the call on later, on a thread of its own (Direct3D's debug layer,
    // while the queue still waits for a fence), so that one signal is seen twice, the second time after newer ones.
    bool Signal(uint32_t f, uint64_t value, const Point& at, uint64_t completed) noexcept
    {
        if (f >= kFences) return false;
        Timeline& line = fences_[f];
        if (line.refused != Refusal::eNone) return false;
        const bool known = line.writer != kInvalid;
        const Refusal why = at.queue >= kQueues ? Refusal::eNoQueue
            : known && at.queue != line.writer ? Refusal::eTwoQueues
            : known && completed > line.value ? Refusal::eElsewhere
            : value == UINT64_MAX || (value <= completed && value > line.value) ? Refusal::eRewound : Refusal::eNone;
        if (why != Refusal::eNone) {
            Reject(f, why);
            return false;
        }
        if (known && value <= line.value) {
            // Of the two sightings of one signal the earlier stands for less, and is the right one.
            for (Mark& mark : line.marks)
                if (mark.value == value)
                    for (uint32_t i = 0; i < kQueues; ++i) mark.seen[i] = (std::min)(mark.seen[i], at.seen[i]);
            return true;
        }
        line.value = value;
        line.writer = at.queue;
        Mark& mark = line.marks[line.next++ % line.marks.size()];
        mark.value = value;
        mark.seen = at.seen;
        // The waits this signal lets go: nothing before it had reached their value (Await).
        for (auto& wait : waiting_)
            if (wait.fence == f && wait.value <= value) {
                Join(wait.reader, mark.seen);
                wait = {};
            }
        return true;
    }
    // Once the wait's call has returned. It says something of what the queue is given from now on, and a call that is
    // inside was judged when it went in, without it.
    bool Wait(uint32_t reader, uint32_t f, uint64_t value) noexcept
    {
        const Mark* const mark = reader < kQueues ? Find(f, value) : nullptr;
        if (!mark) return false;
        Join(reader, mark->seen);
        return true;
    }
    // A wait put on the queue before the signal it waits for. Only for a value above every signal seen: a lower one was
    // reached by a signal no longer kept, which the next one does not stand for.
    void Await(uint32_t reader, uint32_t f, uint64_t value) noexcept
    {
        if (reader >= kQueues || f >= kFences || fences_[f].refused != Refusal::eNone || value <= fences_[f].value) return;
        waiting_[waitingNext_++ % waiting_.size()] = {reader, f, value};
    }
};

// V1.8.1: the reads of one texture, by queue. A read changes neither what the texture holds nor its state. Unreal Engine 5
// reads its depth on the compute queue while the direct queue goes on reading it, with no fence between the two, and
// needs none. Only what moves the texture to another state, as the feed's copy does, has to come after every read.
struct Readers
{
    struct Span { uint64_t from = 0, last = 0; };   // the last call that read it, or the first of those that overlapped
    std::array<Span, kQueues> queues{};
    void Note(const Order& order, Ticket now) noexcept
    {
        if (now.queue >= kQueues || !now.value) return;
        Span& span = queues[now.queue];
        if (span.last == now.value) return;
        if (!span.last || !order.Inside(now.queue, span.from, span.last)) span.from = now.value;
        span.last = now.value;
    }
    // A queue whose reads `reader` is not known to come after; kInvalid when it comes after them all.
    uint32_t Ahead(const Order& order, uint32_t reader) const noexcept
    {
        for (uint32_t q = 0; q < kQueues; ++q)
            if (queues[q].last && !order.Follows(reader, {q, queues[q].last}, queues[q].from)) return q;
        return kInvalid;
    }
    uint32_t Mask() const noexcept
    {
        uint32_t mask = 0;
        for (uint32_t q = 0; q < kQueues; ++q) mask |= queues[q].last ? 1u << q : 0u;
        return mask;
    }
};
}
