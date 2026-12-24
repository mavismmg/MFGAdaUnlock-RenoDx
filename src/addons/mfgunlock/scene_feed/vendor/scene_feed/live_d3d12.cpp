// SceneFeed live, the DirectX 12 observer (live_d3d12.h).
//
// The hooks sit on the function bodies behind the runtime's tables, found from temporary objects when the device is
// created, so a wrapper layer above the native objects changes nothing and views made long before the first frame are
// seen. They do three kinds of work:
//   - The device hooks (view creation, descriptor copies) run from the moment they are placed. They keep one table
//     current: which depth texture, or which render target in a velocity format, a CPU descriptor names. Nothing can
//     find that out later, so this is the one part that works while no chain is attached.
//   - The list hooks are one atomic load until a chain is attached (and one more, the jitter's gate, in the calls the
//     jitter below works in). Attached, each list notes what it does to those textures in a state of its own, found by
//     the list's address without a lock: draws per binding, depth clears, and the barriers that name one of them.
//   - ExecuteCommandLists replays the notes of the lists it is given, in execution order, into one table: draws this
//     frame, clears, draws since the last clear, and the resource state each texture was left in.
// At Present the copies go onto the feed's own list: barrier to copy source, copy, barrier back to the state found.
//
// One thing is put on a list of the game's, and only while the feed asks for it: the sub-pixel jitter (SetJitter).
// While the scene's depth target is bound, the viewports on the list are copies of the game's moved by the offset, and
// the game's own go back as soon as another depth target, or none, is bound. A list keeps the game's viewports, what
// is on it in their place and what its draws were recorded with beside its other notes. While the jitter is off none
// of this runs: the calls it works in load its gate and go on. The gate stays up for a list that still holds moved
// viewports, whether or not a chain is attached by then, until that list has the game's own back.
//
// A state is only ever what was seen: the StateAfter of the last legacy barrier, or the write state a draw or a clear
// needs. A list that was not seen recording, an enhanced barrier, or half of a split barrier leaves it unknown, and an
// unknown state means no copy until something establishes it again.
//
// Lifetime: a resource pointer from a view is an identity and nothing more. Our reference to a picked texture is taken
// inside ExecuteCommandLists, for a list that writes to it, which is when the game itself has to be keeping it alive.
// Everything of ours the GPU may still be reading waits for a fence on the presenting queue before it is released.
//
// The game's anti-aliasing pass (d3d12taa.1, live_d3d12.h SetGameEffects) needs more of the game's frame than the
// targets: every shader-resource, unordered-access, constant-buffer and colour render-target view (a table of their
// own, without locks: a lost entry costs a pass that is not judged that frame), every root signature and pipeline as it
// is made (d3d12_bindings.h reads them), and on each list the descriptor heaps, root signatures, root arguments and
// pipeline state, which is also what is put back after the TAA event records on the game's list.
#include "scene_feed/live_d3d12.h"
#include "d3d12_fence.h"
#include "scene_feed/cost.h"
#include "scene_feed/census_policy.h"
#include "scene_feed/d3d12_bindings.h"
#include "scene_feed/live.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/capture_order.h"
#include "scene_feed/scene_graph.h"
#include "scene_feed/view_table.h"
#include "scene_feed/layer_policy.h"
#include "scene_feed/frame_snapshot.h"
#include "scene_feed/mip_bias_policy.h"
#include "single_module.h"
#if !defined(MFG_SCENEFEED_TESTING)
#include "overlay_native.h"
#endif
#include <d3d12.h>
#include "scene_feed_dxbc/depth.h"
#include "scene_feed_dxbc/taa.h"
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

namespace scene_feed::live12
{
namespace
{
using Microsoft::WRL::ComPtr;

constexpr wchar_t kLogPrefix[] = L"SCENEFEED_LIVE d3d12 ";
constexpr size_t kViewShards = 16;
constexpr size_t kMaxViewsPerShard = 32768;
constexpr uint32_t kMaxDescriptorsCopied = 65536;
constexpr size_t kListSlots = 16384;          // a power of two, twice kMaxListStates
constexpr size_t kMaxListStates = 8192;
constexpr size_t kListProbes = 64;
constexpr size_t kMaxListEvents = 65536;
constexpr size_t kMaxListTargets = 64;
constexpr size_t kViewCacheSlots = 8;         // a power of two
constexpr size_t kMaxTracked = 96;
constexpr size_t kMaxRegistry = 8192;
constexpr size_t kBloomWords = 1024;          // 65536 bits
constexpr size_t kMaxRetired = 256;
// A picked texture nothing was drawn to for this many frames is let go of (the pick stays): the game most likely
// released it, and ours would be its last reference. An unpicked target is forgotten after as many.
constexpr uint64_t kForgetFrames = 120;
constexpr DWORD kFenceWaitMs = 1000;
constexpr uint32_t kMaxPickLogs = 12;
constexpr UINT kMaxIndirectDraws = 1024;
// D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_DEPTH, which older Windows SDK headers don't name.
constexpr UINT kPassReadOnlyDepth = 0x8;
constexpr UINT kMaxViewports = D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
// The parts of the jitter's gate (gJitterGate). Below kJitterWanted: the lists that hold moved viewports.
constexpr uint64_t kJitterWanted = 1ull << 31, kJitterSession = 1ull << 32;

constexpr uint32_t kOnceAntiCheat = 1u << 0, kOnceQueue = 1u << 1, kOnceLate = 1u << 2, kOnceLoader = 1u << 3,
    kOnceObjects = 1u << 4, kOnceTracked = 1u << 5, kOnceLists = 1u << 6, kOnceEnhanced = 1u << 7, kOnceUnseen = 1u << 8,
    kOnceJitterRange = 1u << 9, kOnceJitterHooks = 1u << 10, kOnceTaaHooks = 1u << 11, kOnceCopier = 1u << 12,
    kOnceRegistry = 1u << 13, kOnceWatch = 1u << 14;

// The game's anti-aliasing pass (d3d12taa.1).
constexpr size_t kWriteSlots = 8192;                   // a power of two
constexpr uint32_t kMaxRootParameters = 64, kMaxRootValues = 64;
constexpr uint32_t kPassReads = 16, kPassWrites = 8;
constexpr uint32_t kRangeCap = 16;                     // registers read of an unbounded range, or of a fallback range
constexpr size_t kMaxRegistered = 262144;              // root signatures and pipelines kept (each table)
// A frame's constants: four sources (root constants, constant buffers) of up to 1024 floats each, as the DirectX 11
// observer keeps them.
constexpr uint32_t kDumpSlots = 4, kDumpFloats = 1024, kDumpBytes = kDumpFloats * 4, kDumpFrames = 16;
constexpr uint32_t kConstantFloats = kDumpSlots * kDumpFloats, kConstantsInFlight = 8, kConstantsHistory = 256, kJitterFrames = 160;
constexpr uint32_t kLogFirstFloats = 64, kLogChanging = 32, kMaxTraces = 32;
constexpr uint32_t kEffectsWatch = 1u << 0, kEffectsTaa = 1u << 1;
// What the anti-aliasing pass's outcomes say once each.
constexpr uint32_t kTaaLoggedEvent = 1u << 0, kTaaLoggedLeft = 1u << 1, kTaaLoggedWaiting = 1u << 2, kTaaLoggedIdle = 1u << 3,
    kTaaLoggedRefused = 1u << 4, kTaaLoggedWarming = 1u << 5;

enum class Kind : uint8_t { eNone = 0, eDepth = 1, eVelocity = 2 };

// Why a pick was not copied, or why a texture's state is not known. Describe shows the name for the last whole frame.
enum class Skip : uint8_t
{
    eNone, eNoCapture, eNoPick, eIdle, eMsaa, eLayout, eSimultaneous, eFormat, eDevice, eDiscarded, eCleared, eEnhanced,
    eUnseenList, eSplitBarrier, eStateNotSeen, eNoReference, eChanged, eCreate, eQueueOrder, eCount
};
constexpr const char* kSkipNames[] = {
    "-", "no_capture", "no_pick", "idle", "msaa", "layout", "simultaneous_access", "format", "device", "discarded", "cleared",
    "enhanced_barrier", "unseen_list", "split_barrier", "state_not_seen", "no_reference", "changed", "create",
    "queue_order_unknown",
};
static_assert(std::size(kSkipNames) == size_t(Skip::eCount));

// What a texture is, as far as a copy of it cares.
struct Shape
{
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t flags = 0;
    uint16_t samples = 0, mips = 0, layers = 0;
    bool flat = false;                 // a two-dimensional texture
    bool operator==(const Shape&) const = default;
};

// What a view says about the texture behind it, read while the view was being created: the one moment the game hands
// the pointer over alive.
// Keep pointer generations distinct from view indices. Graph IDs describe
// a single plane-zero view, never a callable pointer or an ownership proof.
constexpr uint64_t kStorageMask = (1ull << 40) - 1;
graph::Id GraphId(const void* object, UINT sub) noexcept
{
    const auto raw = reinterpret_cast<uintptr_t>(object);
    return !raw || !sub ? raw : (graph::Mix(raw,sub) | (uint64_t(1) << 63));
}

struct ViewEntry
{
    ID3D12Resource* resource = nullptr;   // an identity; dereferenced only where the game must be keeping it alive
    uint64_t key = 0;                     // the identity the feed sees (addresses get reused)
    Shape shape{};
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    Kind kind = Kind::eNone;              // eNone: a known view that names no target (another mip or layer)
    order::Placement place{};             // the texture's memory, when the hooks saw it made
    bool readOnly = false;                // a depth view that can't write depth
    UINT mip = 0, slice = 0;
    bool Valid() const noexcept { return shape.flat && mip < shape.mips && slice < shape.layers && mip < 16; }
    bool SingleBase() const noexcept { return !mip && !slice && shape.layers == 1; }
    UINT Sub() const noexcept { return mip + slice * shape.mips; }
    UINT Width() const noexcept { return (std::max)(1u, shape.width >> mip); }
    UINT Height() const noexcept { return (std::max)(1u, shape.height >> mip); }
    bool operator==(const ViewEntry&) const = default;
};

struct ViewShard
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<SIZE_T, ViewEntry> views;
};

enum class Phase : uint8_t { eIdle, eOpen, eClosed };

// eWrite, eClear, eWipe and eDiscard name one of the list's targets by index. eJitter names nothing. The rest name a
// resource by address, because a barrier comes with no view.
enum class EventKind : uint32_t
{
    eWrite,      // value: draws while it was bound for writing (0: only the state that needs)
    eClear,      // value: the depth it was cleared to, as bits
    eWipe,       // contents reset without a value (a render pass beginning with a clear of colour, or a discard)
    eDiscard,    // contents given up at the end of a render pass
    eBarrier,    // value: the StateAfter of a legacy transition
    eSplit,      // the first half of a split transition
    eEnhanced,   // touched by an enhanced barrier
    eGone,       // DiscardResource, or aliased away
    eAccess,     // a read of the base subresource on a possibly different queue
    eKeep,       // a selected, fully written attachment copied just before destructive reuse
    eJitter,     // subject: what the list's viewports are moved by from here on, packed like gJitter (0: not moved)
    eWindow,     // subject: the game's active viewport, before any camera offset
};

struct Event
{
    EventKind kind;
    uint32_t value;
    uint64_t subject;
    UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
};

struct CachedView
{
    SIZE_T handle = 0;
    uint64_t generation = 0;
    bool found = false;
    ViewEntry view{};
};

// A list's root signature for one kind of work (compute or graphics) and the arguments given since it was set
// (d3d12taa.1): what a pass reads through, and what is put back after the TAA event.
struct RootState
{
    const void* signature = nullptr;                       // ID3D12RootSignature*, as the game set it
    const d3d12_bindings::RootLayout* layout = nullptr;    // null: not known (made before the hooks, or not readable)
    uint64_t set = 0;                                      // parameters given since the signature was set
    uint64_t values[kMaxRootParameters]{};                 // a table's GPU descriptor handle, or a root descriptor's address
    uint32_t constants[kMaxRootValues]{};                  // root constants, at each parameter's place in the layout's pool
};

// gamecam.1: where the game's camera is among what the draws into the scene's depth bind (CameraOnDraw): the root
// signature and parameter, the descriptor of its table (0 for a root parameter), what the parameter is, and the float the
// camera starts at and its packing (live_policy::SceneCamera's offset and columns).
enum class CameraSource : uint8_t { eRootBuffer = 0, eTableBuffer = 1, eRootConstants = 2 };
struct CameraPlace
{
    bool found = false;
    const void* signature = nullptr;
    uint32_t parameter = 0, slot = 0;
    CameraSource source = CameraSource::eRootBuffer;
    uint32_t offset = 0;
    bool columns = false;
};

// One per command list, reused for the list's whole life and never freed. No lock: a list is recorded, closed,
// submitted and reset by one thread at a time, which is Direct3D's own rule for it.
// What a shader-resource, unordered-access, constant-buffer or colour render-target view says. eNull: a view of
// nothing (a hole the shader reads as zero); a handle not in the table at all is not known.
enum class Binding : uint8_t { eNone = 0, eNull = 1, eRead = 2, eWrite = 3, eWriteOther = 4, eConstants = 5, eColour = 6 };

struct BindingView
{
    Binding kind = Binding::eNone;
    ID3D12Resource* resource = nullptr;     // an identity, like ViewEntry's
    uint64_t address = 0;                   // a constant buffer's
    uint32_t width = 0, height = 0;         // of the viewed mip
    uint32_t bytes = 0;                     // a constant buffer's
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
    bool whole = false;                     // mip 0 of a texture of one layer and one sample
    bool simultaneous = false;              // D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS: its state decays behind barriers
    UINT sub = 0;
    bool copyOnly = false;
};

// MFG Unlock: how far FSR 2's own passes have come on a list this frame (OnBuiltUpscaler).
struct BuiltUpscaler
{
    uint32_t stage = 0;                // 0 none, 1 its picture is known, 2 its depth and vectors, 3 its accumulated image
    uint64_t frame = 0;
    ID3D12Resource* color = nullptr;   // identities, valid while the list records
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* accumulated = nullptr;
    uint32_t width = 0, height = 0, outWidth = 0, outHeight = 0;
    bool lost = false;                 // the memory behind one of them was given away
    live_policy::Fsr2Constants numbers;
    float values[48]{};                // the constants as read, for the log
    uint32_t floats = 0;
};

struct ListState
{
    BuiltUpscaler built;
    uint64_t epoch = 0;                // the attachment its Reset happened in
    Phase phase = Phase::eIdle;
    bool overflowed = false;           // more happened on it than is kept: it counts as a list that was not seen
    bool depthUnknown = false;         // a depth view is bound that the table doesn't know
    int32_t depth = -1;                // the bound depth target when draws can write it, as an index into targets
    int32_t velocity[8]{};
    uint32_t velocityCount = 0;
    int32_t passDiscards[9]{};         // targets the open render pass gives up when it ends
    uint32_t passDiscardCount = 0;
    // CPU render-target descriptors are consumed by OMSetRenderTargets.
    // The application may immediately reuse the same descriptor memory.
    std::array<BindingView,8> colours{};
    layers::Sequence overlay{};
    ID3D12Resource* boundOutput = nullptr;
    ID3D12Resource* layerCopy = nullptr;    // held by its source until the game has finished executing the list
    bool outputTouched = false, inPass = false, predicated = false;
    D3D12_VIEWPORT outputViewport{};
    struct Saved { ID3D12Resource* object = nullptr; uint64_t key = 0; };
    Saved kept[2]{};
    SIZE_T handles[9]{};               // what the output merger was last given: eight colour slots, then depth
    uint64_t boundGeneration = 0;      // the view table's generation those were looked up in
    uint32_t pendingDraws = 0;         // draws since the last note
    uint32_t unknownDepthDraws = 0, enhancedBarriers = 0;
    // The sub-pixel jitter (SetJitter). The game's viewports and its depth view are followed only while the jitter's
    // gate is up, so each is kept with the gate's session it was seen in.
    uint64_t jitter = 0;               // what the viewports on the list are moved by, packed like gJitter (0: they are the game's own)
    uint64_t boundDepth = 0;           // the key of the depth target behind the bound depth view, writable or not (0: none)
    uint32_t boundWidth = 0, boundHeight = 0;
    uint32_t boundSession = 0, viewSession = 0;
    uint32_t jitterMoves = 0;          // times moved viewports went onto the list
    uint32_t viewportCount = 0;        // the viewports the game last set (0: none known)
    D3D12_VIEWPORT viewports[kMaxViewports]{};
    std::vector<ViewEntry> targets;
    std::vector<order::Layout> layouts;
    std::vector<order::Placement> aliases;   // the memory taken by aliasing barriers that name no texture going out
    graph::Trace trace;
    std::vector<Event> events;
    CachedView cache[kViewCacheSlots];
    // The game's anti-aliasing pass (d3d12taa.1): what the list's passes run with since its Reset, and the state each
    // texture's last legacy transition on it left it in (its first subresource; a texture not in it is not known).
    bool direct = false;               // a DIRECT list (a COMPUTE list's passes are judged, the TAA event is not taken there)
    RootState compute, graphics;
    ID3D12DescriptorHeap* heaps[2]{};
    uint32_t heapCount = 0;
    SIZE_T viewCpu = 0;                // the shader-visible CBV/SRV/UAV heap's start (0: none set)
    uint64_t viewGpu = 0, viewBytes = 0;
    ID3D12PipelineState* pipeline = nullptr;
    bool pipelineKnown = false;        // `pipeline` is what is on the list (a Reset, ClearState or SetPipelineState was seen)
    bool bundled = false;              // a bundle ran on it: what it left bound is not known
    bool colourNoted = false;          // the bound colour targets were stamped as drawn since they were bound
    std::unordered_map<const void*, uint32_t> states;
    // gamecam.1 (CameraOnDraw): the camera's place as of gCameraVersion `cameraVersion`, and this frame's on the list
    // (`cameraFrame`): what was read last (its address, or a hash of root constants), and the batches noted as candidates.
    CameraPlace cameraPlace;
    uint64_t cameraVersion = 0, cameraFrame = 0, cameraAddress = 0;
    uint32_t cameraNoted = 0;
};

struct ListSlot
{
    std::atomic<void*> list{nullptr};
    std::atomic<ListState*> state{nullptr};
};

// One scene-sized depth target or velocity candidate that an executed list wrote to.
struct Tracked
{
    ViewEntry view{};                  // as last bound
    bool dead = false;                 // its address belongs to something else now
    bool foreign = false;              // not the attached device's, or not what the view said
    bool stateKnown = false;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    Skip stateWhy = Skip::eStateNotSeen;
    bool enhanced = false, layoutKnown = false;
    order::Layout layout{};
    order::Ticket access{};            // the last submission that drew into it, emptied it or moved it to another state
    uint64_t accessFrom = 0;           // that one, or the first of those that overlapped on it
    order::Readers readers{};          // the submissions that only read it: `access` is the last that did more
    bool crossed = false;              // the submission being merged overlapped an earlier use of it
    uint64_t unorderedFrame = 0;
    struct Segment {
        ID3D12Resource* object = nullptr; // owned by the selected source
        uint32_t draws = 0;
        uint64_t jitter = 0;
        bool moved = false, mixed = false;
        live_policy::DepthDirection direction{};
        live_policy::SceneRegion region{};
    } kept;
    live_policy::WindowVotes windows{};
    bool discarded = false;
    live_policy::DepthDirection direction{};
    uint32_t draws = 0, clears = 0, tail = 0;   // this frame: draws, clears, draws since the last clear
    // Of the tail (a depth target's only): the draws recorded with the viewport moved, what the last of them were
    // moved by (packed like gJitter), and whether more than one offset was among them.
    uint32_t movedDraws = 0;
    uint64_t jitter = 0;
    bool jitterMixed = false;
    uint64_t lastFrame = 0;
};

struct Pick
{
    uint64_t key = 0;
    ComPtr<ID3D12Resource> held;       // our reference to the game's texture
    ComPtr<ID3D12Resource> copy;       // ours
    Shape copyOf{};                    // the source the copy was made for
    DXGI_FORMAT copyFormat = DXGI_FORMAT_UNKNOWN;
    uint64_t copyKey = 0;              // whose contents the copy holds (0: nobody's)
    uint32_t copyDraws = 0;
    live_policy::SceneRegion copyRegion{};
    bool fromSegment = false;
    live_policy::DepthDirection copyDirection{};
    uint64_t copyJitter = 0;           // what the draws the copy holds were moved by, packed like gJitter
    bool copyMoved = false, copyMixed = false;   // any of them were; not all of them by the one offset
    bool read = false;                 // the copy is made by a shader that reads the texture as it is (ReadableNow)
    bool copied = false;               // this frame
    Skip why = Skip::eNoCapture;       // this frame
};

struct VelocityUse
{
    uint64_t key = 0;
    uint32_t rank = 0, draws = 0;
};

// The velocity candidate: the best view format, then the most draws. It has live_policy::DepthPicker's patience, so
// two targets that trade places from frame to frame don't restart the feed's audit each time, and equals stay as they are.
class VelocityPicker
{
public:
    uint64_t Update(const VelocityUse* uses, size_t count, uint64_t preferred = 0) noexcept
    {
        const VelocityUse* best = nullptr;
        const VelocityUse* current = nullptr;
        for (size_t index = 0; index < count; ++index)
        {
            const VelocityUse& use = uses[index];
            if (preferred && use.key == preferred && use.draws) {
                main_ = preferred;
                challenger_ = 0;
                streak_ = unused_ = 0;
                return main_;
            }
            if (use.key == main_) current = &use;
            if (use.draws < live_policy::kMinSceneDraws) continue;
            if (!best || Better(use, *best) || (!Better(*best, use) && use.key < best->key)) best = &use;
        }
        if (!main_)
        {
            main_ = best ? best->key : 0;
            challenger_ = 0;
            streak_ = unused_ = 0;
            return main_;
        }
        const bool used = current && current->draws;
        unused_ = used ? 0 : unused_ + 1;
        const bool better = best && best->key != main_ && (!used || Better(*best, *current));
        if (!better) { challenger_ = 0; streak_ = 0; }
        else if (best->key == challenger_) ++streak_;
        else { challenger_ = best->key; streak_ = 1; }
        if (better && (unused_ >= live_policy::kDepthVanishFrames || streak_ >= live_policy::kDepthSwitchFrames))
        {
            main_ = best->key;
            challenger_ = 0;
            streak_ = unused_ = 0;
        }
        return main_;
    }
    void Forget(uint64_t key) noexcept
    {
        if (key == main_) { main_ = 0; unused_ = 0; }
        if (key == challenger_) { challenger_ = 0; streak_ = 0; }
    }

private:
    static bool Better(const VelocityUse& left, const VelocityUse& right) noexcept
    {
        return left.rank > right.rank || (left.rank == right.rank && left.draws > right.draws);
    }
    uint64_t main_ = 0, challenger_ = 0;
    uint32_t streak_ = 0, unused_ = 0;
};

// A depth target that is not the size of the scene, for the one line that says so when nothing is picked.
struct OtherDepth
{
    uint64_t key = 0;
    uint32_t width = 0, height = 0, draws = 0;
};

struct FrameStats
{
    uint32_t lists = 0, unseen = 0, enhancedBarriers = 0, unknownDepthDraws = 0, races = 0, refused = 0;
    uint32_t jitterMoves = 0;          // times moved viewports went onto the lists that ran
    uint32_t overlaps = 0, crossed = 0;   // submissions that went in while another was inside; those that shared a target with it
    uint32_t aliases = 0, aliasLosses = 0;   // aliasing barriers naming no texture going out; those that took the depth pick's contents
    std::array<OtherDepth, 8> other{};
};

// What Describe shows: the last whole frame.
struct Shown
{
    bool valid = false;
    int depthQueue = -1, reader = -1;
    uint32_t fencesRefused = 0, fencesKnown = 0, depthReaders = 0;
    int depthAhead = -1;               // a queue whose reads of the depth the presenting one is not known to come after
    uint32_t outputWidth = 0, outputHeight = 0;
    uint32_t depthTargets = 0, velocityCandidates = 0;
    uint64_t depthKey = 0, velocityKey = 0;
    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN, velocityFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t depthWidth = 0, depthHeight = 0, depthDraws = 0, depthClears = 0, depthTail = 0, velocityDraws = 0;
    bool depthStateKnown = false, velocityStateKnown = false, reversedKnown = false, reversed = false;
    uint32_t depthState = 0, velocityState = 0;
    Skip depthStateWhy = Skip::eStateNotSeen, velocityStateWhy = Skip::eStateNotSeen;
    Skip depthSkip = Skip::eNoPick, velocitySkip = Skip::eNoPick;
    uint64_t jitter = 0;               // what the depth pick's draws were moved by, packed like gJitter
    bool jittered = false, jitterMixed = false;
    FrameStats stats{};
};

struct Registered
{
    uint64_t key = 0;
    Shape shape{};
};

struct Retired
{
    ComPtr<ID3D12Resource> object;
    uint64_t fence = 0;                // 0: the queue has not been signalled since it was retired
};

// ---- the game's anti-aliasing pass (d3d12taa.1): its tables ----
// Which texture was last written by a pass the observer saw recorded, in which frame (gRecordFrame) and in what order.
struct WriteSlot
{
    SRWLOCK lock = SRWLOCK_INIT;
    graph::Id resource = 0;
    uint64_t frame = 0, order = 0, window = 0;
};

// A pipeline as it was made: whether it is a compute one, and the registers its shader (the pixel shader of a graphics
// one) declares. `reflected` false: its bytecode carries neither PSV0 nor RDEF.
struct PipelineInfo
{
    shader_threads::Group threads{};
    layers::Draw blend = layers::Draw::Unknown;
    bool compute = false;
    bool reflected = false;
    std::vector<d3d12_bindings::ShaderRegisters> registers;
    std::string names;                      // a compute shader's textures by name, where it says them (TraceUpscaler)
};

// Where an anti-aliasing pass's constants come from: root constants (their values, taken as they were set) or a
// constant buffer at an address (copied on the feed's list at Capture).
struct ConstantSource
{
    uint8_t kind = 0;                       // 0: none, 1: root constants, 2: a buffer
    uint32_t parameter = 0, offset = 0;     // the root parameter, and the descriptor's offset in its table
    uint64_t address = 0;
    uint32_t bytes = 0;                     // of the buffer, to read (live_policy::ConstantWindow)
    bool open = false;                      // its size is not declared: `bytes` ends with the memory page, the buffer may not
    uint32_t count = 0;                     // root constants
    uint32_t values[kMaxRootValues]{};
};

// One frame's anti-aliasing pass: found at its record, read at the frame's Capture.
struct TaaFrame
{
    uint64_t generation = 0;
    uint64_t frame = 0;                     // gRecordFrame when it was recorded
    bool found = false;
    bool leftOut = false, kept = false, event = false;
    float jitterX = 0.0f, jitterY = 0.0f;
    uint32_t period = 0;
    uint32_t width = 0, height = 0, outputWidth = 0, outputHeight = 0;   // SceneCapture::taaWidth and the rest
    ConstantSource sources[kDumpSlots];
    uint32_t sourceCount = 0;
};

// A frame's constants on their way back: copied at Capture, waiting for the fence EndFrame signals.
struct ConstantsPending
{
    uint64_t generation = 0;
    uint64_t frame = 0;                     // 0: free
    uint64_t fence = 0;                     // 0: not signalled yet
    uint32_t bytes[kDumpSlots]{};           // copied from a buffer into the slot's place
    uint32_t parameter[kDumpSlots]{};
    uint32_t count[kDumpSlots]{};           // root constants kept below
    uint32_t values[kDumpSlots][kMaxRootValues]{};
};

struct ConstantsEntry
{
    uint64_t frame = 0;                     // 0: none (or not read)
    float values[kConstantFloats];
};

// The finder of the game's camera offset, and the pass's numbers for the log. Under gTaaMutex.
struct TaaState
{
    TaaFrame current;
    const void* sampledPipeline = nullptr;
    uint64_t sampledLayout = 0, generation = 0;
    std::unique_ptr<ConstantsEntry[]> history;     // kConstantsHistory, by frame
    std::unique_ptr<float[]> rows;                 // kJitterFrames rows for FindGameJitter
    uint32_t bytes[kDumpSlots]{}, parameter[kDumpSlots]{};
    live_policy::GameJitterFind jitter;
    // floor.2: the place the offset was last found at, looked at first once it is lost (RefindGameJitter).
    live_policy::GameJitterFind remembered;
    uint64_t lostAt = 0;
    uint32_t misses = 0, losses = 0, gaps = 0, refinds = 0;
    uint64_t read = 0;
    bool logged = false, searchLogged = false;
    ULONGLONG searchLoggedAt = 0;
    uint64_t judged = 0, touching = 0, unknownRoot = 0, seen = 0, left = 0, events = 0, kept = 0, warming = 0;
    uint32_t outcomes = 0;                         // kTaaLogged*: each said once
    uint32_t traces = 0, traceWidth = 0, traceHeight = 0;
    // V1.8.1: twice each, so that an engine's many passes over the vectors leave room for its anti-aliasing.
    struct Trace { const void* pipeline = nullptr; uint32_t count = 0; } traced[16];
    uint32_t tracedCount = 0;
    const char* unproven = nullptr;                // why the pass was last kept as not proven, and how often that was said
    uint32_t unprovenLogs = 0;
    // The unique pass traced from Present gets priority. While the graph is
    // learning, observe the latest picture to collect camera constants only.
    // Replacement separately requires matching history on the current call.
    struct Candidate
    {
        const void* pipeline = nullptr;
        uint64_t pictureOrder = 0;
    };
    Candidate candidates[8];
    uint32_t candidateCount = 0;
    uint64_t candidatesFrame = 0;
    const void* chosen = nullptr;
    const void* challenger = nullptr;
    uint64_t chosenSeen = 0;                       // the last frame the chosen pipeline's pass was judged
    uint32_t streak = 0, choices = 0;
    bool severalLogged = false;
};

// Everything that allocates, created once when the hooks are placed and never destroyed, so nothing is released from
// a static destructor while the process tears down.
struct Core
{
    std::array<ViewShard, kViewShards> views;
    std::unique_ptr<ListSlot[]> lists = std::make_unique<ListSlot[]>(kListSlots);
    std::atomic<size_t> listCount{0};
    std::vector<void*> hooks;                 // the hooked function bodies, under gAttachMutex

    // Guards everything below it. Never held while a view shard's lock is taken.
    std::mutex mutex;
    std::unordered_map<ID3D12Resource*, Registered> registry;   // which key an address has, and for what texture
    uint64_t nextKey = 0;
    bool attached = false;
    ComPtr<ID3D12Device> device;              // native, held from Attach to Detach
    ComPtr<ID3D12CommandQueue> queue;         // native: the presenting queue
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceValue = 0;
    uint32_t outputWidth = 0, outputHeight = 0;
    uint64_t frame = 1;
    graph::Discovery graph;
    graph::Id displayed = 0;
    uint32_t nextDisplay = 0;
    graph::Id layerTarget = 0;
    ComPtr<ID3D12Resource> layerCopy;
    order::Ticket layerTicket{};
    std::vector<Tracked> tracked;
    std::array<ComPtr<ID3D12CommandQueue>, order::kQueues> queues{};
    std::array<ComPtr<ID3D12Fence>, order::kFences> timelines{};
    order::Order ordering;
    order::Ticket submission{};
    // V1.8.1: the steps of the frame's trace that each submission still inside ExecuteCommandLists put there.
    struct Traced { order::Ticket ticket; size_t begin = 0, end = 0; };
    std::vector<Traced> traced;
    uint32_t reader = order::kInvalid;
    uint64_t orderNoted = 0;                  // NoteOrderLocked's last line, and how many there were
    uint32_t orderNotes = 0, fenceNotes = 0;
    live_policy::DepthPicker depthPicker;
    VelocityPicker velocityPicker;
    Pick depth, velocity, otherDepth, otherVelocity;
    FrameStats stats;
    Shown shown;
    bool captureOpen = false;                 // copies are on the feed's list and that list has not been submitted yet
    uint32_t pickLogs = 0;
    std::vector<Retired> retired;
    std::vector<ComPtr<IUnknown>> parked;     // deliberately never released

    // ---- the game's anti-aliasing pass (d3d12taa.1) ----
    ViewTable<BindingView> bindings;                                                             // locks of its own
    std::unique_ptr<WriteSlot[]> writes = std::make_unique<WriteSlot[]>(kWriteSlots);           // no lock
    // Root signatures and pipelines as they were made. The objects behind the tables are never freed: a list keeps
    // pointers to them, and an address the runtime hands out again only gets a new entry.
    SRWLOCK registryLock = SRWLOCK_INIT;
    std::unordered_map<const void*, const d3d12_bindings::RootLayout*> layouts;
    std::unordered_map<const void*, const PipelineInfo*> pipelines;
    std::vector<std::unique_ptr<d3d12_bindings::RootLayout>> layoutStore;
    std::vector<std::unique_ptr<PipelineInfo>> pipelineStore;
    // Under `mutex`: what copies a frame's constant buffers on the feed's list, and the copies on their way back.
    ComPtr<ID3D12RootSignature> copyRoot;
    ComPtr<ID3D12PipelineState> copyPipeline;
    ComPtr<ID3D12Resource> copyBuffer, copyReadback;   // default (written through a root UAV) and readback, mapped
    const uint8_t* copyMapped = nullptr;
    bool copyFailed = false;
    ConstantsPending pending[kConstantsInFlight];
    // MFG Unlock 2.0.0: what reads a depth without moving it to another state (RecordReadLocked).
    ComPtr<ID3D12RootSignature> readRoot;
    ComPtr<ID3D12PipelineState> readPipeline, readColors;
    ComPtr<ID3D12DescriptorHeap> readHeap;
    uint32_t readNext = 0;
    bool readFailed = false;
};

class SrwExclusive
{
public:
    explicit SrwExclusive(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~SrwExclusive() { ReleaseSRWLockExclusive(&lock_); }
    SrwExclusive(const SrwExclusive&) = delete;
    SrwExclusive& operator=(const SrwExclusive&) = delete;
private:
    SRWLOCK& lock_;
};

class SrwShared
{
public:
    explicit SrwShared(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockShared(&lock_); }
    ~SrwShared() { ReleaseSRWLockShared(&lock_); }
    SrwShared(const SrwShared&) = delete;
    SrwShared& operator=(const SrwShared&) = delete;
private:
    SRWLOCK& lock_;
};

// ---- shared with the game's rendering threads ----
std::atomic<bool> gActive{false};              // a chain is attached: the list and queue hooks work
std::atomic<uint64_t> gEpoch{0};               // one per attachment
std::atomic<uint64_t> gViewGeneration{1};      // moves whenever the view table changes
std::atomic<ID3D12Device*> gDevice{nullptr};   // identities, compared and never dereferenced
std::atomic<ID3D12CommandQueue*> gQueue{nullptr};
std::atomic<void*> gFeedList{nullptr};         // the list Capture last recorded on: the feed's own, never the game's
std::atomic<DWORD> gPresentThread{0};          // between Capture and EndFrame: the thread that is presenting
std::atomic<bool> gFirstPending{false};        // the frame's first submission has not been seen yet
std::atomic<UINT> gRtvIncrement{0};
std::atomic<uint32_t> gLogged{0};
std::atomic<uint32_t> gSkipsLogged[2];
std::array<std::atomic<uint64_t>, kBloomWords> gBloom{};   // addresses a depth or velocity view was ever made for
thread_local int tInside = 0;

// The sub-pixel jitter. The offset SetJitter was given, both floats in one word so that no reader sees half of an
// update: x's bits low, y's high. 0: off.
std::atomic<uint64_t> gJitter{0};
// What the calls the jitter works in load first, and all they load of it while its low half is 0. Bit 31
// (kJitterWanted): an offset is wanted. Below it: the lists that hold moved viewports, which are followed until each
// has the game's own back. High half, the session: one per time the offset went from off to on. While the low half
// is 0 nothing follows what the game sets on its lists, so what a list kept from an earlier session is not what is
// on it now, and is not used.
std::atomic<uint64_t> gJitterGate{0};
std::atomic<uint64_t> gSceneDepth{0};          // the depth pick's key as of the last EndFrame (0: none): whose draws are moved

// Set once before any hook can run, and the same pointer after that.
Core* gCore = nullptr;

// ---- the game's anti-aliasing pass (d3d12taa.1) ----
std::atomic<uint32_t> gEffects{0};             // kEffectsWatch | kEffectsTaa (SetGameEffects)
std::atomic<bool> gTaaEvent{false};            // SetTaaEvent
std::atomic<TaaHandler> gTaaHandler{nullptr};
std::atomic<uint64_t> gRecordFrame{1};         // the frame the game's lists are recording: EndFrame moves it on
std::atomic<uint64_t> gWriteOrder{0};
std::atomic<UINT> gViewIncrement{0};           // the CBV/SRV/UAV descriptor size
std::atomic<bool> gTaaHooked{false};           // every hook the TAA event needs is in place, each on a body of its own
std::mutex gTaaMutex;                          // guards *gTaa; taken after a core's mutex, never before it
TaaState* gTaa = nullptr;                      // made with gCore, never freed

// The picks as of the last EndFrame, for the passes the game records meanwhile (under gPicksLock).
struct PickShape
{
    ID3D12Resource* resource = nullptr;        // an identity; alive while a pass that reads it is recorded
    uint64_t key = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0, draws = 0;
    bool reversedKnown = false, reversed = false;
};
SRWLOCK gPicksLock = SRWLOCK_INIT;
PickShape gDepthShape, gVelocityShape;
std::atomic<ID3D12Resource*> gOutputs[8]{};
bool IsOutput(ID3D12Resource* image) noexcept
{
    if (image) for (auto& id : gOutputs) if (id.load(std::memory_order_relaxed) == image) return true;
    return false;
}

void ForgetOutputs(Core& core) noexcept
{
    for (auto& id : gOutputs) id.store(nullptr,std::memory_order_relaxed);
    core.nextDisplay = 0;
    core.layerTarget = 0;
    core.layerTicket = {};
}
graph::Id gTracedPipeline = 0;
uint64_t gTracedLayout = 0;
graph::Outputs gTracedOutputs;
uint32_t gDisplayedSlot = graph::kWrites;

// ---- under gAttachMutex ----
std::mutex gAttachMutex;
bool gHooksPlaced = false, gRefused = false;

// SetJitter and Detach change the offset and the gate's wanted bit under this one, so that an offset is only ever
// seen with the gate up. Taken after gAttachMutex, never before it.
std::mutex gJitterMutex;

struct InsideScope
{
    InsideScope() noexcept { ++tInside; }
    ~InsideScope() { --tInside; }
    InsideScope(const InsideScope&) = delete;
    InsideScope& operator=(const InsideScope&) = delete;
};

inline bool Active() noexcept
{
    return gActive.load(std::memory_order_acquire) && tInside == 0;
}

// The jitter has something to do in this call: an offset is wanted, or a list still holds moved viewports. Whether a
// chain is attached is not asked: a list left holding moved viewports when the chain went is given the game's own
// back all the same.
inline bool Jittering() noexcept
{
    return uint32_t(gJitterGate.load(std::memory_order_acquire)) != 0 && tInside == 0;
}

inline uint32_t JitterSession() noexcept
{
    return uint32_t(gJitterGate.load(std::memory_order_acquire) >> 32);
}

uint64_t PackJitter(float x, float y) noexcept
{
    uint32_t bits[2]{};
    std::memcpy(&bits[0], &x, sizeof(x));
    std::memcpy(&bits[1], &y, sizeof(y));
    return uint64_t(bits[0]) | (uint64_t(bits[1]) << 32);
}

void UnpackJitter(uint64_t jitter, float& x, float& y) noexcept
{
    const uint32_t bits[2] = {uint32_t(jitter), uint32_t(jitter >> 32)};
    std::memcpy(&x, &bits[0], sizeof(x));
    std::memcpy(&y, &bits[1], sizeof(y));
}

void LogLine(const wchar_t* format, ...) noexcept
{
    wchar_t text[1600];
    constexpr size_t prefix = std::size(kLogPrefix) - 1;
    std::memcpy(text, kLogPrefix, sizeof(kLogPrefix));
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text + prefix, std::size(text) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(text);
}

bool Once(uint32_t bit) noexcept
{
    return !(gLogged.fetch_or(bit, std::memory_order_acq_rel) & bit);
}

const char* SkipName(Skip skip) noexcept
{
    return size_t(skip) < std::size(kSkipNames) ? kSkipNames[size_t(skip)] : "?";
}

const char* FormatName(DXGI_FORMAT format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_UNKNOWN: return "-";
    case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
    case DXGI_FORMAT_R32_TYPELESS: return "R32";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32S8";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8";
    case DXGI_FORMAT_D16_UNORM: return "D16";
    case DXGI_FORMAT_R16_TYPELESS: return "R16";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
    case DXGI_FORMAT_R16G16_SNORM: return "R16G16_SNORM";
    case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
    case DXGI_FORMAT_R16G16B16A16_SNORM: return "R16G16B16A16_SNORM";
    case DXGI_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
    case DXGI_FORMAT_R8G8_SNORM: return "R8G8_SNORM";
    default: return nullptr;
    }
}

void FormatText(DXGI_FORMAT format, char* text, size_t count) noexcept
{
    if (const char* const name = FormatName(format)) std::snprintf(text, count, "%s", name);
    else std::snprintf(text, count, "format%u", unsigned(format));
}

// The typeless family of a velocity view format, which a copy has to stay inside.
DXGI_FORMAT ColorFamily(DXGI_FORMAT format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
        return DXGI_FORMAT_R32G32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return DXGI_FORMAT_R8G8_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

Shape ShapeOf(const D3D12_RESOURCE_DESC& desc) noexcept
{
    Shape shape;
    shape.width = uint32_t(desc.Width);
    shape.height = desc.Height;
    shape.format = desc.Format;
    shape.flags = uint32_t(desc.Flags);
    shape.samples = uint16_t(desc.SampleDesc.Count);
    shape.mips = desc.MipLevels;
    shape.layers = desc.DepthOrArraySize;
    shape.flat = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    return shape;
}

// The object beneath any wrapper layer, which is what the detours see. In a test build, the object itself.
template<class T> bool Native(IUnknown* input, ComPtr<T>& output) noexcept
{
    output.Reset();
#if !defined(MFG_SCENEFEED_TESTING)
    if (single_overlay::native::Unwrap(input, output) && output) return true;
    output.Reset();
#endif
    return input && SUCCEEDED(input->QueryInterface(IID_PPV_ARGS(&output))) && output;
}

// MFG Unlock: ReShade's hook on a resource's GetDevice answers with its wrapper (overlay_native.h, OwnerDevice).
bool OwnerDevice(ID3D12Resource* resource, ComPtr<ID3D12Device>& device) noexcept
{
    ComPtr<ID3D12Device> reported;
    return SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(&reported))) && reported && Native(reported.Get(), device);
}

// Separate because a pointer from a stale table entry could in principle be gone: structured exception handling can't
// share a function with objects that need unwinding.
bool SafeAddRef(ID3D12Resource* resource) noexcept
{
    __try
    {
        resource->AddRef();
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Where a resource is (order::Placement), left on it by the creation hooks as private data of the mod's own, which goes
// with the resource: an address used again never answers for the one before.
constexpr GUID kPlacementGuid = {0x5d2f6c1e, 0x93b4, 0x4a07, {0x8e, 0x51, 0x2b, 0x7a, 0xc4, 0x0d, 0x96, 0x3f}};
void KeepPlacement(void* made, const order::Placement& place) noexcept
{
    ComPtr<ID3D12Object> object;
    if (made && place.Known() && SUCCEEDED(static_cast<IUnknown*>(made)->QueryInterface(IID_PPV_ARGS(&object))) && object)
        object->SetPrivateData(kPlacementGuid, UINT(sizeof(place)), &place);
}
// Only for a resource the game hands over alive. Unknown: made before the hooks, or in a way they do not follow.
order::Placement PlacementOf(ID3D12Resource* resource) noexcept
{
    order::Placement place;
    UINT bytes = UINT(sizeof(place));
    if (!resource || FAILED(resource->GetPrivateData(kPlacementGuid, &bytes, &place)) || bytes != sizeof(place)) return {};
    return place;
}

bool SafeDescribe(ID3D12Resource* resource, D3D12_RESOURCE_DESC& desc) noexcept
{
    __try
    {
        desc = resource->GetDesc();
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// ---- the always-on tables ----
size_t ShardOf(SIZE_T handle) noexcept { return size_t((handle >> 5) ^ (handle >> 9)) & (kViewShards - 1); }

bool LookupView(SIZE_T handle, ViewEntry& view) noexcept
try
{
    if (!handle) return false;
    ViewShard& shard = gCore->views[ShardOf(handle)];
    SrwShared guard(shard.lock);
    const auto found = shard.views.find(handle);
    if (found == shard.views.end()) return false;
    view = found->second;
    return true;
}
catch (...) { return false; }

void StoreView(SIZE_T handle, const ViewEntry& view) noexcept
try
{
    if (!handle) return;
    ViewShard& shard = gCore->views[ShardOf(handle)];
    {
        SrwExclusive guard(shard.lock);
        const auto found = shard.views.find(handle);
        if (found != shard.views.end())
        {
            if (found->second == view) return;
            found->second = view;
        }
        else
        {
            if (shard.views.size() >= kMaxViewsPerShard) return;
            shard.views.emplace(handle, view);
        }
    }
    // After the table: a list that cached the old entry under the old generation looks again.
    gViewGeneration.fetch_add(1, std::memory_order_acq_rel);
}
catch (...) {}

void EraseView(SIZE_T handle) noexcept
try
{
    if (!handle) return;
    ViewShard& shard = gCore->views[ShardOf(handle)];
    {
        // Nearly every call finds nothing to erase.
        SrwShared guard(shard.lock);
        if (shard.views.find(handle) == shard.views.end()) return;
    }
    {
        SrwExclusive guard(shard.lock);
        if (!shard.views.erase(handle)) return;
    }
    gViewGeneration.fetch_add(1, std::memory_order_acq_rel);
}
catch (...) {}

size_t BloomBit(const void* pointer, int which) noexcept
{
    const uint64_t value = (uint64_t(reinterpret_cast<uintptr_t>(pointer)) >> 4) * (which ? 0x9E3779B97F4A7C15ull : 0xC2B2AE3D27D4EB4Full);
    return size_t(value >> 48);
}

void MarkInteresting(const void* pointer) noexcept
{
    for (int which = 0; which < 2; ++which)
    {
        const size_t bit = BloomBit(pointer, which);
        gBloom[bit >> 6].fetch_or(1ull << (bit & 63), std::memory_order_relaxed);
    }
}

// Whether a depth or velocity view was ever made for this address. Wrong only towards yes, which costs one note that
// names nothing when it is replayed.
inline bool Interesting(const void* pointer) noexcept
{
    if (!pointer) return false;
    const size_t first = BloomBit(pointer, 0), second = BloomBit(pointer, 1);
    return ((gBloom[first >> 6].load(std::memory_order_relaxed) >> (first & 63)) & 1) != 0
        && ((gBloom[second >> 6].load(std::memory_order_relaxed) >> (second & 63)) & 1) != 0;
}

// The key of the texture at this address. A different texture at an address seen before gets a new one.
uint64_t KeyOf(ID3D12Resource* resource, const Shape& shape)
{
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    const auto found = core.registry.find(resource);
    if (found != core.registry.end())
    {
        if (!(found->second.shape == shape)) found->second = Registered{++core.nextKey, shape};
        return found->second.key;
    }
    if (core.registry.size() >= kMaxRegistry)
    {
        // Start over, keeping what the frame's table still names.
        core.registry.clear();
        for (const Tracked& target : core.tracked)
            if (!target.dead && target.view.resource) core.registry[target.view.resource] = Registered{target.view.key & kStorageMask, target.view.shape};
        const auto kept = core.registry.find(resource);
        if (kept != core.registry.end() && kept->second.shape == shape) return kept->second.key;
    }
    const uint64_t key = ++core.nextKey;
    core.registry[resource] = Registered{key, shape};
    return key;
}

void Register(ViewEntry& view, SIZE_T handle)
{
    if (view.kind != Kind::eNone)
    {
        // The same view made again in the same place (engines that rebuild their views every frame) needs no lock.
        ViewEntry old;
        uint64_t storage = LookupView(handle, old) && old.resource == view.resource && old.kind == view.kind && old.shape == view.shape
            ? old.key & kStorageMask : KeyOf(view.resource, view.shape);
        if (!view.Valid() || !storage || storage > kStorageMask || view.Sub() > UINT16_MAX) { EraseView(handle); return; }
        view.key = storage | (uint64_t(view.Sub()) << 40);
        MarkInteresting(view.resource);
    }
    StoreView(handle, view);
}

// A depth view of the first mip and layer names a target. A view of anything else is known and left alone.
void OnDepthView(ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, SIZE_T handle) noexcept
try
{
    if (!handle) return;
    if (!resource) { EraseView(handle); return; }
    ViewEntry view;
    view.resource = resource;
    view.shape = ShapeOf(resource->GetDesc());
    view.place = PlacementOf(resource);
    view.viewFormat = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : view.shape.format;
    view.readOnly = desc && (UINT(desc->Flags) & UINT(D3D12_DSV_FLAG_READ_ONLY_DEPTH)) != 0;
    bool single = view.shape.layers == 1;
    if (desc) {
        switch (desc->ViewDimension) {
        case D3D12_DSV_DIMENSION_TEXTURE2D: view.mip = desc->Texture2D.MipSlice; break;
        case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
            single = desc->Texture2DArray.ArraySize == 1;
            view.mip = desc->Texture2DArray.MipSlice;
            view.slice = desc->Texture2DArray.FirstArraySlice;
            break;
        case D3D12_DSV_DIMENSION_TEXTURE2DMS: break;
        case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
            single = desc->Texture2DMSArray.ArraySize == 1;
            view.slice = desc->Texture2DMSArray.FirstArraySlice;
            break;
        default: single = false; break;
        }
    }
    view.kind = single && view.Valid() ? Kind::eDepth : Kind::eNone;
    Register(view, handle);
}
catch (...) {}

// Only a view in a velocity format is kept. Nearly every render target is in none: its descriptor only has to stop
// naming whatever it named before.
void OnTargetView(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, SIZE_T handle) noexcept
try
{
    if (!handle) return;
    if (!resource || (desc && desc->Format != DXGI_FORMAT_UNKNOWN && !live_policy::VelocityRank(desc->Format)))
    {
        EraseView(handle);
        return;
    }
    ViewEntry view;
    view.resource = resource;
    view.shape = ShapeOf(resource->GetDesc());
    view.place = PlacementOf(resource);
    view.viewFormat = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : view.shape.format;
    bool single = view.shape.layers == 1;
    if (desc) {
        switch (desc->ViewDimension) {
        case D3D12_RTV_DIMENSION_TEXTURE2D:
            single = single && !desc->Texture2D.PlaneSlice;
            view.mip = desc->Texture2D.MipSlice;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
            single = desc->Texture2DArray.ArraySize == 1 && !desc->Texture2DArray.PlaneSlice;
            view.mip = desc->Texture2DArray.MipSlice;
            view.slice = desc->Texture2DArray.FirstArraySlice;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2DMS: break;
        case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
            single = desc->Texture2DMSArray.ArraySize == 1;
            view.slice = desc->Texture2DMSArray.FirstArraySlice;
            break;
        default: single = false; break;
        }
    }
    if (!single || !view.Valid() || !live_policy::VelocityRank(view.viewFormat))
    {
        EraseView(handle);
        return;
    }
    view.kind = Kind::eVelocity;
    Register(view, handle);
}
catch (...) {}

void CopyOneView(SIZE_T destination, SIZE_T source) noexcept
{
    ViewEntry view;
    if (LookupView(source, view)) StoreView(destination, view);
    else EraseView(destination);   // an unknown source makes the destination unknown too
}

void OnCopyDescriptors(UINT destinationRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destinationStarts, const UINT* destinationSizes,
    UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts, const UINT* sourceSizes, UINT increment) noexcept
{
    if (!destinationStarts || !sourceStarts || !increment) return;
    UINT destination = 0, source = 0, destinationOffset = 0, sourceOffset = 0;
    for (uint32_t step = 0; step < kMaxDescriptorsCopied && destination < destinationRanges && source < sourceRanges; ++step)
    {
        const UINT destinationSize = destinationSizes ? destinationSizes[destination] : 1;
        const UINT sourceSize = sourceSizes ? sourceSizes[source] : 1;
        if (destinationOffset >= destinationSize) { ++destination; destinationOffset = 0; continue; }
        if (sourceOffset >= sourceSize) { ++source; sourceOffset = 0; continue; }
        CopyOneView(destinationStarts[destination].ptr + SIZE_T(destinationOffset) * increment, sourceStarts[source].ptr + SIZE_T(sourceOffset) * increment);
        ++destinationOffset;
        ++sourceOffset;
    }
}

// ---- the game's anti-aliasing pass (d3d12taa.1): the views a pass reads and writes through, always on ----
// `copied`: the view came from another place in a heap, where it stays. Constant buffer views are made anew for every use
// by the engines that make them at all, and only their latest ones are kept.
void StoreBinding(SIZE_T handle, UINT increment, const BindingView& view, bool copied = false) noexcept
{
    if (!handle || !gCore) return;
    gCore->bindings.Put(handle, increment, view, !copied && view.kind != Binding::eConstants);
    if (view.kind == Binding::eColour) gViewGeneration.fetch_add(1,std::memory_order_release);
}

bool LookupBinding(SIZE_T handle, UINT increment, BindingView& view) noexcept
{
    return handle && gCore && gCore->bindings.Get(handle, increment, view);
}

void EraseBinding(SIZE_T handle, UINT increment) noexcept
{
    BindingView old;
    if (handle && gCore && gCore->bindings.Erase(handle, increment, old) && old.kind == Binding::eColour)
        gViewGeneration.fetch_add(1,std::memory_order_release);
}

void CopyBinding(SIZE_T destination, SIZE_T source, UINT increment) noexcept
{
    BindingView view;
    if (LookupBinding(source, increment, view)) StoreBinding(destination, increment, view, destination != source);
    else EraseBinding(destination, increment);
}

void OnCopyBindings(UINT destinationRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destinationStarts, const UINT* destinationSizes,
    UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts, const UINT* sourceSizes, UINT increment) noexcept
{
    if (!destinationStarts || !sourceStarts || !increment) return;
    UINT destination = 0, source = 0, destinationOffset = 0, sourceOffset = 0;
    for (uint32_t step = 0; step < kMaxDescriptorsCopied && destination < destinationRanges && source < sourceRanges; ++step)
    {
        const UINT destinationSize = destinationSizes ? destinationSizes[destination] : 1;
        const UINT sourceSize = sourceSizes ? sourceSizes[source] : 1;
        if (destinationOffset >= destinationSize) { ++destination; destinationOffset = 0; continue; }
        if (sourceOffset >= sourceSize) { ++source; sourceOffset = 0; continue; }
        CopyBinding(destinationStarts[destination].ptr + SIZE_T(destinationOffset) * increment, sourceStarts[source].ptr + SIZE_T(sourceOffset) * increment,
            increment);
        ++destinationOffset;
        ++sourceOffset;
    }
}

uint32_t MipSize(UINT64 size, uint32_t mip) noexcept
{
    return mip < 16 ? (std::max)(1u, uint32_t(size >> mip)) : 1u;
}

// A history buffer need not be a render target. Keep single-image colour
// descriptors too, but include them in a pass only on evidence of a recent
// copy. Ordinary material textures must not consume pass slots.
void OnReadView(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, SIZE_T handle) noexcept
try
{
    if (!handle || !gCore) return;
    const UINT increment = gViewIncrement.load(std::memory_order_relaxed);
    BindingView view;
    if (!resource)
    {
        view.kind = Binding::eNull;
        StoreBinding(handle, increment, view);
        return;
    }
    const D3D12_RESOURCE_DESC source = resource->GetDesc();
    const UINT flags = UINT(source.Flags);
    const UINT rendered = UINT(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) | UINT(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        | UINT(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    view.copyOnly = !(flags & rendered);
    if (source.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || (view.copyOnly &&
        (source.MipLevels != 1 || source.DepthOrArraySize != 1 || source.SampleDesc.Count != 1
            || !live_policy::PictureFormat(source.Format))))
    {
        EraseBinding(handle, increment);
        return;
    }
    uint32_t mip = 0, slice = 0;
    if (desc)
    {
        switch (desc->ViewDimension)
        {
        case D3D12_SRV_DIMENSION_TEXTURE2D: mip = desc->Texture2D.MostDetailedMip; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: mip = desc->Texture2DArray.MostDetailedMip; slice = desc->Texture2DArray.FirstArraySlice; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMS: break;
        default:
            EraseBinding(handle, increment);
            return;
        }
    }
    view.kind = Binding::eRead;
    view.resource = resource;
    view.format = source.Format;
    view.viewFormat = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : source.Format;
    view.width = MipSize(source.Width, mip);
    view.height = MipSize(source.Height, mip);
    view.sub = mip + slice * source.MipLevels;
    view.whole = mip == 0 && slice == 0 && source.DepthOrArraySize == 1 && source.SampleDesc.Count == 1;
    view.simultaneous = (flags & UINT(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) != 0;
    StoreBinding(handle, increment, view);
}
catch (...) {}

// An unordered-access view. One of anything but a 2D texture is an output the anti-aliasing judge cannot follow.
void OnWriteView(ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, SIZE_T handle) noexcept
try
{
    if (!handle || !gCore) return;
    const UINT increment = gViewIncrement.load(std::memory_order_relaxed);
    BindingView view;
    view.resource = resource;
    if (!resource)
    {
        view.kind = Binding::eNull;
        StoreBinding(handle, increment, view);
        return;
    }
    const D3D12_RESOURCE_DESC source = resource->GetDesc();
    uint32_t mip = 0, slice = 0;
    bool texture = source.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    if (texture && desc)
    {
        switch (desc->ViewDimension)
        {
        case D3D12_UAV_DIMENSION_TEXTURE2D: mip = desc->Texture2D.MipSlice; break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: mip = desc->Texture2DArray.MipSlice; slice = desc->Texture2DArray.FirstArraySlice; break;
        default: texture = false; break;
        }
    }
    if (!texture)
    {
        view.kind = Binding::eWriteOther;
        StoreBinding(handle, increment, view);
        return;
    }
    view.kind = Binding::eWrite;
    view.format = source.Format;
    view.viewFormat = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : source.Format;
    view.width = MipSize(source.Width, mip);
    view.height = MipSize(source.Height, mip);
    view.sub = mip + slice * source.MipLevels;
    view.whole = mip == 0 && slice == 0 && source.DepthOrArraySize == 1 && source.SampleDesc.Count == 1;
    view.simultaneous = (UINT(source.Flags) & UINT(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) != 0;
    StoreBinding(handle, increment, view);
}
catch (...) {}

void OnConstantView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, SIZE_T handle) noexcept
{
    if (!handle || !gCore) return;
    BindingView view;
    if (!desc || !desc->BufferLocation) view.kind = Binding::eNull;
    else
    {
        view.kind = Binding::eConstants;
        view.address = desc->BufferLocation;
        view.bytes = desc->SizeInBytes;
    }
    StoreBinding(handle, gViewIncrement.load(std::memory_order_relaxed), view);
}

// A render-target view of a 2D texture, whatever its format: what a draw writes, for the passes that read it later.
void OnColourView(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, SIZE_T handle) noexcept
try
{
    if (!handle || !gCore) return;
    const UINT increment = gRtvIncrement.load(std::memory_order_relaxed);
    if (!resource)
    {
        EraseBinding(handle, increment);
        return;
    }
    const D3D12_RESOURCE_DESC source = resource->GetDesc();
    uint32_t mip = 0, slice = 0;
    bool texture = source.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    if (texture && desc)
    {
        switch (desc->ViewDimension)
        {
        case D3D12_RTV_DIMENSION_TEXTURE2D: mip = desc->Texture2D.MipSlice; break;
        case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: mip = desc->Texture2DArray.MipSlice; slice = desc->Texture2DArray.FirstArraySlice; break;
        case D3D12_RTV_DIMENSION_TEXTURE2DMS: break;
        default: texture = false; break;
        }
    }
    if (!texture)
    {
        EraseBinding(handle, increment);
        return;
    }
    BindingView view;
    view.kind = Binding::eColour;
    view.resource = resource;
    view.format = source.Format;
    view.viewFormat = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : source.Format;
    view.width = MipSize(source.Width, mip);
    view.height = MipSize(source.Height, mip);
    view.sub = mip + slice * source.MipLevels;
    view.whole = mip == 0 && slice == 0 && source.DepthOrArraySize == 1 && source.SampleDesc.Count == 1;
    view.simultaneous = (UINT(source.Flags) & UINT(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) != 0;
    StoreBinding(handle, increment, view);
}
catch (...) {}

// Which frame last wrote a texture, and in what order (gWriteOrder): what makes a picture this frame's, and a history
// the previous frame's.
size_t WriteSlotOf(graph::Id id) noexcept
{
    const uint64_t value = (uint64_t(id) >> 4) * 0x9E3779B97F4A7C15ull;
    return size_t(value >> 51) & (kWriteSlots - 1);
}

// Recording threads may update the same slot, even for unrelated resources.
// Publish all fields together, including the exact mip and array slice.
void NoteWritten(graph::Id id, uint64_t window = 0) noexcept
{
    if (!id || !gCore) return;
    WriteSlot& slot = gCore->writes[WriteSlotOf(id)];
    SrwExclusive guard(slot.lock);
    const uint64_t frame = gRecordFrame.load(std::memory_order_acquire);
    if (slot.resource == id && slot.frame == frame && slot.window != window) window = 0;
    slot.resource = id;
    slot.frame = frame;
    slot.order = gWriteOrder.fetch_add(1, std::memory_order_relaxed) + 1;
    slot.window = window;
}

bool WrittenAt(graph::Id id, uint64_t& frame, uint64_t& order, uint64_t& window) noexcept
{
    if (!id || !gCore) return false;
    WriteSlot& slot = gCore->writes[WriteSlotOf(id)];
    SrwShared guard(slot.lock);
    if (slot.resource != id) return false;
    frame = slot.frame;
    order = slot.order;
    window = slot.window;
    return true;
}

// ---- root signatures and pipelines, as they are made ----
const d3d12_bindings::RootLayout* FindLayout(const void* signature) noexcept
{
    if (!signature || !gCore) return nullptr;
    Core& core = *gCore;
    SrwShared guard(core.registryLock);
    const auto found = core.layouts.find(signature);
    return found == core.layouts.end() ? nullptr : found->second;
}

const PipelineInfo* FindPipeline(const void* pipeline) noexcept
{
    if (!pipeline || !gCore) return nullptr;
    Core& core = *gCore;
    SrwShared guard(core.registryLock);
    const auto found = core.pipelines.find(pipeline);
    return found == core.pipelines.end() ? nullptr : found->second;
}

using DeserializerFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);

void OnRootSignatureMade(void* object, const void* blob, SIZE_T size) noexcept
try
{
    if (!object || !gCore) return;
    ComPtr<ID3D12RootSignature> signature;
    if (FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&signature))) || !signature) return;
    Core& core = *gCore;
    // A new layout at a released signature's address must not inherit its tables
    // if the deserializer is unavailable or this description is unreadable.
    {
        SrwExclusive guard(core.registryLock);
        core.layouts.erase(signature.Get());
    }
    if (!blob || !size) return;
    static const DeserializerFn deserialize = []() noexcept -> DeserializerFn {
        const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        return d3d12 ? reinterpret_cast<DeserializerFn>(GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer")) : nullptr;
    }();
    if (!deserialize) return;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> deserializer;
    if (FAILED(deserialize(blob, size, IID_PPV_ARGS(&deserializer))) || !deserializer) return;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
    if (FAILED(deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc)) || !desc) return;
    auto layout = std::make_unique<d3d12_bindings::RootLayout>();
    if (!d3d12_bindings::BuildLayout(*desc, *layout)) return;
    SrwExclusive guard(core.registryLock);
    if (core.layoutStore.size() >= kMaxRegistered)
    {
        if (Once(kOnceRegistry)) LogLine(L"more than %zu root signatures or pipelines: the rest are not read", kMaxRegistered);
        return;
    }
    core.layoutStore.push_back(std::move(layout));
    core.layouts[signature.Get()] = core.layoutStore.back().get();
}
catch (...) {}

layers::Draw Blend(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc) noexcept
{
    if (!desc || desc->NumRenderTargets != 1 || desc->SampleDesc.Count != 1 || !(desc->SampleMask & 1)
        || desc->DepthStencilState.DepthEnable || desc->DepthStencilState.StencilEnable
        || desc->BlendState.AlphaToCoverageEnable || desc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE)
        return layers::Draw::Unknown;
    const auto& b = desc->BlendState.RenderTarget[0];
    if (b.LogicOpEnable || (b.RenderTargetWriteMask & 7u) != 7u) return layers::Draw::Unknown;
    if (!b.BlendEnable) return layers::Draw::Opaque;
    return b.BlendOp == D3D12_BLEND_OP_ADD && b.DestBlend == D3D12_BLEND_INV_SRC_ALPHA
        && (b.SrcBlend == D3D12_BLEND_ONE || b.SrcBlend == D3D12_BLEND_SRC_ALPHA)
        ? layers::Draw::Alpha : layers::Draw::Unknown;
}

void OnPipelineMade(void* object, const D3D12_SHADER_BYTECODE& shader, bool compute,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc = nullptr) noexcept
try
{
    if (!object || !gCore) return;
    ComPtr<ID3D12PipelineState> pipeline;
    if (FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&pipeline))) || !pipeline) return;
    d3d12_bindings::ShaderRegisters registers[64];
    uint32_t count = 0;
    const bool reflected = shader.pShaderBytecode && shader.BytecodeLength
        && d3d12_bindings::ReadShader(shader.pShaderBytecode, shader.BytecodeLength, registers, uint32_t(std::size(registers)), count);
    const auto threads = compute ? shader_threads::Read(shader.pShaderBytecode, shader.BytecodeLength) : shader_threads::Group{};
    Core& core = *gCore;
    SrwExclusive guard(core.registryLock);
    const auto blend = Blend(desc);
    const auto old = core.pipelines.find(pipeline.Get());
    if (old != core.pipelines.end())
    {
        // Library hits may return the same object repeatedly. Save space in the
        // bounded registry, but never inherit the declarations at a reused address.
        const PipelineInfo& prior = *old->second;
        if (reflected && prior.reflected && prior.blend == blend && prior.compute == compute
            && prior.threads == threads && prior.registers.size() == count
            && std::equal(prior.registers.begin(), prior.registers.end(), registers, [](const auto& a, const auto& b) {
                return a.kind == b.kind && a.space == b.space && a.lower == b.lower && a.upper == b.upper;
            })) return;
        core.pipelines.erase(old);
    }
    if (!reflected && threads.Missing() && blend == layers::Draw::Unknown) return;
    if (core.pipelineStore.size() >= kMaxRegistered)
    {
        if (Once(kOnceRegistry)) LogLine(L"more than %zu root signatures or pipelines: the rest are not read", kMaxRegistered);
        return;
    }
    auto info = std::make_unique<PipelineInfo>();
    info->compute = compute;
    info->threads = threads;
    info->reflected = reflected;
    info->blend = blend;
    if (reflected) info->registers.assign(registers, registers + count);
    if (compute)
    {
        char names[320];
        d3d12_bindings::ReadNames(shader.pShaderBytecode, shader.BytecodeLength, names, sizeof(names));
        info->names = names;
    }
    core.pipelineStore.push_back(std::move(info));
    core.pipelines[pipeline.Get()] = core.pipelineStore.back().get();
}
catch (...) {}

// ---- per-list state: the recording path, no locks ----
size_t ListHash(const void* list) noexcept
{
    uint64_t value = uint64_t(reinterpret_cast<uintptr_t>(list));
    value ^= value >> 17;
    value *= 0x9E3779B97F4A7C15ull;
    return size_t(value >> 32) & (kListSlots - 1);
}

ListState* FindList(const void* list) noexcept
{
    ListSlot* const slots = gCore->lists.get();
    size_t at = ListHash(list);
    for (size_t probe = 0; probe < kListProbes; ++probe, at = (at + 1) & (kListSlots - 1))
    {
        const void* const owner = slots[at].list.load(std::memory_order_acquire);
        if (owner == list) return slots[at].state.load(std::memory_order_acquire);
        if (!owner) return nullptr;
    }
    return nullptr;
}

// A slot is claimed once and kept: a list's address means that list, or the next one the runtime puts there.
ListState* EnsureList(void* list)
{
    if (ListState* const found = FindList(list)) return found;
    Core& core = *gCore;
    if (core.listCount.load(std::memory_order_relaxed) >= kMaxListStates)
    {
        if (Once(kOnceLists)) LogLine(L"more than %zu command lists: the rest are not seen recording", kMaxListStates);
        return nullptr;
    }
    auto fresh = std::make_unique<ListState>();
    ListSlot* const slots = core.lists.get();
    size_t at = ListHash(list);
    for (size_t probe = 0; probe < kListProbes; ++probe, at = (at + 1) & (kListSlots - 1))
    {
        void* expected = nullptr;
        if (slots[at].list.compare_exchange_strong(expected, list, std::memory_order_acq_rel))
        {
            core.listCount.fetch_add(1, std::memory_order_relaxed);
            ListState* const state = fresh.release();
            slots[at].state.store(state, std::memory_order_release);
            return state;
        }
        if (expected == list) return slots[at].state.load(std::memory_order_acquire);
    }
    return nullptr;
}

bool Lookup(ListState& state, SIZE_T handle, ViewEntry& view) noexcept
{
    if (!handle) return false;
    CachedView& cached = state.cache[size_t((handle >> 5) ^ (handle >> 11)) & (kViewCacheSlots - 1)];
    // Read before the table is: an entry that changes meanwhile is found stale the next time.
    const uint64_t generation = gViewGeneration.load(std::memory_order_acquire);
    if (cached.handle != handle || cached.generation != generation)
    {
        cached.found = LookupView(handle, cached.view);
        cached.handle = handle;
        cached.generation = generation;
    }
    if (cached.found) view = cached.view;
    return cached.found;
}

int32_t TargetIndex(ListState& state, const ViewEntry& view)
{
    for (size_t index = 0; index < state.targets.size(); ++index)
        if (state.targets[index].key == view.key) return int32_t(index);
    if (state.targets.size() >= kMaxListTargets)
    {
        state.overflowed = true;
        return -1;
    }
    state.targets.push_back(view);
    return int32_t(state.targets.size() - 1);
}

void Push(ListState& state, EventKind kind, uint32_t value, uint64_t subject,
    UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
    if (state.events.size() >= kMaxListEvents)
    {
        state.overflowed = true;
        return;
    }
    state.events.push_back(Event{kind, value, subject, sub});
}

uint64_t Subject(const void* resource) noexcept
{
    return uint64_t(reinterpret_cast<uintptr_t>(resource));
}

// The draws since the last note go to what was bound while they ran. Called before anything that has to come after
// them in the list's order.
void Flush(ListState& state)
{
    const uint32_t draws = state.pendingDraws;
    if (!draws) return;
    state.pendingDraws = 0;
    if (state.depth >= 0) Push(state, EventKind::eWrite, draws, uint64_t(state.depth));
    else if (state.depthUnknown) state.unknownDepthDraws += draws;
    for (uint32_t slot = 0; slot < state.velocityCount; ++slot) Push(state, EventKind::eWrite, draws, uint64_t(state.velocity[slot]));
}

void Unbind(ListState& state) noexcept
{
    state.colours = {};
    state.boundOutput = nullptr;
    std::memset(state.handles, 0, sizeof(state.handles));
    state.boundGeneration = 0;
    state.depth = -1;
    state.depthUnknown = false;
    state.velocityCount = 0;
    state.colourNoted = false;
}

void AddVelocity(ListState& state, int32_t index) noexcept
{
    if (index < 0 || state.velocityCount >= std::size(state.velocity)) return;
    for (uint32_t slot = 0; slot < state.velocityCount; ++slot)
        if (state.velocity[slot] == index) return;
    state.velocity[state.velocityCount++] = index;
}

// What the list's viewports are moved by changes here (0: the game's own are on it again). The draws so far were
// recorded with what was on it before, and the gate counts the list for as long as it holds moved ones.
void NoteJitter(ListState& state, uint64_t jitter) noexcept
{
    if (state.jitter == jitter) return;
    if (!state.jitter) gJitterGate.fetch_add(1, std::memory_order_acq_rel);
    else if (!jitter) gJitterGate.fetch_sub(1, std::memory_order_acq_rel);
    state.jitter = jitter;
    try
    {
        Flush(state);
        Push(state, EventKind::eJitter, 0, jitter);
    }
    catch (...)
    {
        state.overflowed = true;   // the notes are short of this: the list counts as one that was not seen
    }
}

// The list has no viewports any more (a Reset, a Close): nothing of the jitter's is on it and nothing is kept.
void ForgetJitter(ListState& state) noexcept
{
    if (state.jitter) gJitterGate.fetch_sub(1, std::memory_order_acq_rel);
    state.jitter = 0;
    state.viewportCount = 0;
    state.boundDepth = 0;
}

// The bindings the TAA event puts back start as a Reset or ClearState leaves them: nothing bound, `pipeline` set.
void ForgetBindings(ListState& state, ID3D12PipelineState* pipeline) noexcept
{
    state.compute = RootState{};
    state.graphics = RootState{};
    state.heaps[0] = state.heaps[1] = nullptr;
    state.heapCount = 0;
    state.viewCpu = 0;
    state.viewGpu = state.viewBytes = 0;
    state.pipeline = pipeline;
    state.pipelineKnown = true;
    state.bundled = false;
}

void Open(ListState& state, bool recorded, bool direct, ID3D12PipelineState* pipeline)
{
    state.events.clear();
    state.trace.Reset();
    state.targets.clear();
    state.layouts.clear();
    state.aliases.clear();
    state.kept[0] = state.kept[1] = {};
    state.outputTouched = state.inPass = state.predicated = false;
    state.outputViewport = {};
    state.layerCopy = nullptr;
    state.overlay.Clear();
    state.overflowed = false;
    state.pendingDraws = state.unknownDepthDraws = state.enhancedBarriers = 0;
    state.passDiscardCount = 0;
    Unbind(state);
    ForgetJitter(state);
    state.jitterMoves = 0;
    state.direct = direct;
    ForgetBindings(state, pipeline);
    state.states.clear();
    state.built = {};
    state.epoch = gEpoch.load(std::memory_order_acquire);
    state.phase = recorded ? Phase::eOpen : Phase::eIdle;
}

void OnReset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline) noexcept
try
{
    // A bundle is replayed inside another list and counted there.
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    const bool recorded = type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ListState* const state = recorded ? EnsureList(list) : FindList(list);
    if (state) Open(*state, recorded, type == D3D12_COMMAND_LIST_TYPE_DIRECT, pipeline);
}
catch (...) {}

// A list is born open, without a Reset.
void OnListCreated(D3D12_COMMAND_LIST_TYPE type, void* object, ID3D12PipelineState* pipeline) noexcept
try
{
    if ((type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) || !object) return;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&list))) || !list) return;
    if (ListState* const state = EnsureList(list.Get())) Open(*state, true, type == D3D12_COMMAND_LIST_TYPE_DIRECT, pipeline);
}
catch (...) {}

void OnClose(const void* list) noexcept
try
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    ForgetJitter(*state);   // nothing more is drawn through its viewports: there is nothing to put back
    Flush(*state);
    state->phase = Phase::eClosed;
}
catch (...) {}

// The colour targets bound for the list's draws are drawn into this frame (d3d12taa.1: what makes a picture this
// frame's), stamped once per binding while the feed watches the game's passes.
void NoteColourTargets(ListState& state) noexcept
{
    state.colourNoted = true;

    const auto& vp = state.outputViewport;
    const auto region = live_policy::WindowVotes::Pack(vp.TopLeftX,vp.TopLeftY,vp.Width,vp.Height);
    graph::Step geometry;
    if (state.depth >= 0 && size_t(state.depth) < state.targets.size()) {
        const auto& depth = state.targets[size_t(state.depth)];
        geometry.depth = GraphId(depth.resource,depth.Sub());
        if (!depth.readOnly) NoteWritten(geometry.depth,region);
        geometry.preserves = true;
    }
    for (const auto& view : state.colours)
        if (view.kind == Binding::eColour) {
            NoteWritten(GraphId(view.resource,view.sub),region);
            if (geometry.depth) geometry.Write(GraphId(view.resource,view.sub));
        }
    state.trace.Record(geometry);
}

// ---- the game's camera at the scene's depth draws (gamecam.1) ----
// The camera a game draws its scene with (live_policy::SceneCameraAt: its projection times its view), read where the
// draws into the scene's depth target bind it for the vertex stage: a root constant buffer, a constant buffer in a
// descriptor table, or root constants. A constant buffer is read on the CPU where the game wrote it, in a buffer of an
// upload heap it mapped (the Map and Unmap hooks keep where each one's GPU addresses are). The place the camera is in
// (the root signature, the parameter, the descriptor, the float it starts at and its packing) is found once, at
// Capture, among what the frame's draws into the scene's depth bound most (IdentifyCameraLocked); from then on each list
// reads it at its first such draw, and again only where the address changes. The frame's camera with the frame
// before's makes the capture's ClipToPrevClip, and its jitter gives the anti-aliasing pass the offset DLSS needs where
// the game's constants never told it (Elden Ring, 25 Nov: game_jitter period=0, its anti-aliasing kept).

// A buffer in an upload heap the game mapped. Under gMappedLock.
struct MappedBuffer
{
    uint64_t gpu = 0, bytes = 0;
    const uint8_t* cpu = nullptr;
    const void* resource = nullptr;    // an identity only
    uint32_t maps = 0;
};
SRWLOCK gMappedLock = SRWLOCK_INIT;
std::vector<MappedBuffer>* gMapped = nullptr;   // by GPU address; made with the hooks, never freed
std::atomic<bool> gMapHooked{false};

// No C++ object in here: __try keeps a buffer the game let go of while it was mapped from ending the game.
bool CopyGuarded(void* to, const void* from, size_t bytes) noexcept
{
    __try
    {
        std::memcpy(to, from, bytes);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    return true;
}

// Up to `most` bytes from GPU address `address`, as the CPU sees them where the game mapped them, into `out`: the bytes
// read (to the buffer's end at most), 0 where no mapped buffer holds the address.
uint32_t ReadMapped(uint64_t address, uint32_t most, void* out) noexcept
{
    if (!address || !most || !out || !gMapped) return 0;
    const uint8_t* from = nullptr;
    uint64_t room = 0;
    AcquireSRWLockShared(&gMappedLock);
    const std::vector<MappedBuffer>& mapped = *gMapped;
    auto at = std::upper_bound(mapped.begin(), mapped.end(), address,
        [](uint64_t value, const MappedBuffer& buffer) { return value < buffer.gpu; });
    if (at != mapped.begin())
    {
        --at;
        if (address >= at->gpu && address - at->gpu < at->bytes)
        {
            from = at->cpu + (address - at->gpu);
            room = at->bytes - (address - at->gpu);
        }
    }
    ReleaseSRWLockShared(&gMappedLock);
    if (!from) return 0;
    const uint32_t bytes = uint32_t((std::min)(room, uint64_t(most)));
    return CopyGuarded(out, from, bytes) ? bytes : 0;
}

// The Map hook's work: a buffer in a heap the CPU writes (an upload heap, or a custom one it writes through), mapped
// whole, is kept with where its GPU addresses are for the CPU. A range another buffer had (one the game let go of
// without Unmap) is this one's now.
void OnMapped(ID3D12Resource* resource, void* cpu) noexcept
{
    if (!resource || !cpu || !gMapped) return;
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc.Width) return;
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_HEAP_FLAGS flags{};
    if (FAILED(resource->GetHeapProperties(&heap, &flags))) return;
    const bool written = heap.Type == D3D12_HEAP_TYPE_UPLOAD || (heap.Type == D3D12_HEAP_TYPE_CUSTOM
        && (heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE || heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK));
    if (!written) return;
    const uint64_t gpu = resource->GetGPUVirtualAddress();
    if (!gpu) return;
    MappedBuffer buffer;
    buffer.gpu = gpu;
    buffer.bytes = desc.Width;
    buffer.cpu = static_cast<const uint8_t*>(cpu);
    buffer.resource = resource;
    buffer.maps = 1;
    AcquireSRWLockExclusive(&gMappedLock);
    try
    {
        // Kept in GPU address order, without overlaps: the buffer at `gpu`, if any, is found by a binary search.
        std::vector<MappedBuffer>& mapped = *gMapped;
        const auto byAddress = [](const MappedBuffer& entry, uint64_t value) { return entry.gpu < value; };
        auto at = std::lower_bound(mapped.begin(), mapped.end(), gpu, byAddress);
        if (at != mapped.end() && at->gpu == gpu && at->resource == resource)
        {
            ++at->maps;
            at->cpu = buffer.cpu;
        }
        else
        {
            // Those it overlaps: the one before it reaching into it, and those starting inside it.
            auto first = at;
            if (first != mapped.begin() && std::prev(first)->gpu + std::prev(first)->bytes > gpu) --first;
            auto last = at;
            while (last != mapped.end() && last->gpu < gpu + buffer.bytes) ++last;
            at = mapped.erase(first, last);
            mapped.insert(at, buffer);
        }
    }
    catch (...) {}
    ReleaseSRWLockExclusive(&gMappedLock);
}

// The Unmap hook's work, before the mapping goes: the buffer's last Unmap takes it away.
void OnUnmapping(ID3D12Resource* resource) noexcept
{
    if (!resource || !gMapped) return;
    // A texture has no GPU address, and none is kept.
    const uint64_t gpu = resource->GetGPUVirtualAddress();
    if (!gpu) return;
    AcquireSRWLockExclusive(&gMappedLock);
    std::vector<MappedBuffer>& mapped = *gMapped;
    const auto at = std::lower_bound(mapped.begin(), mapped.end(), gpu,
        [](const MappedBuffer& entry, uint64_t value) { return entry.gpu < value; });
    if (at != mapped.end() && at->gpu == gpu && at->resource == resource)
    {
        if (at->maps > 1) --at->maps;
        else mapped.erase(at);
    }
    ReleaseSRWLockExclusive(&gMappedLock);
}

// A place the frame's draws into the scene's depth bound while the camera's is not known: its latest address (or its
// root constants) and the draws that bound it.
struct CameraCandidate
{
    const void* signature = nullptr;
    uint32_t parameter = 0, slot = 0;
    CameraSource source = CameraSource::eRootBuffer;
    uint64_t address = 0;
    uint32_t bytes = 0, draws = 0;
    uint32_t constantCount = 0;
    float constants[kMaxRootValues]{};
};
constexpr uint32_t kCameraCandidates = 24, kCameraIdentify = 6, kCameraSeen = 4, kCameraFound = 8;
constexpr uint32_t kCameraReadFloats = 1024;        // 4 KB of a constant buffer read when its place is searched
constexpr uint32_t kCameraJitterFrames = 8;          // the jitter's history (CameraJitterNow)
constexpr uint32_t kCameraSearchFrames = 600;        // frames of looking without a camera before the log says so
constexpr uint32_t kCameraLostFrames = 300;          // frames of the scene's draws without the camera at its place
constexpr uint32_t kCameraReports = 4;
constexpr uint32_t kCameraListNotes = 32;            // batches a list a frame noted as candidates

// Under gCameraMutex.
struct CameraState
{
    CameraPlace place;
    // This frame's cameras (gRecordFrame `frame`), with the draws each was read at; `lookedFrame`: the last frame read at.
    uint64_t frame = 0, lookedFrame = 0;
    live_policy::SceneCamera seen[kCameraSeen];
    uint32_t seenDraws[kCameraSeen]{};
    uint32_t seenCount = 0;
    // While the place is not known: the frame's candidates, and what the last search found and where (a camera found
    // again at another place a frame later is the frame before's, kept for motion vectors, not the frame's own).
    uint64_t candidatesFrame = 0;
    CameraCandidate candidates[kCameraCandidates];
    uint32_t candidateCount = 0;
    uint64_t foundFrame = 0;
    CameraPlace foundPlaces[kCameraFound];
    live_policy::SceneCamera foundCameras[kCameraFound];
    uint32_t foundCount = 0;
    // The frame before's camera, and this frame's ClipToPrevClip (`cameraFrame`: the frame it is for).
    live_policy::SceneCamera last;
    uint64_t lastFrame = 0, pickedFrame = 0, cameraFrame = 0;
    float camera[11]{};
    // The picked cameras' jitter, newest at jitterAt - 1.
    float jitter[kCameraJitterFrames][2]{};
    uint32_t jitterAt = 0, jitterCount = 0;
    // For DescribeCamera.
    uint64_t looks = 0, reads = 0, frames = 0, cameras = 0, several = 0, refused = 0, unreadable = 0, searches = 0,
        identified = 0, lost = 0, taaJitters = 0;
    uint32_t searchFrames = 0, missFrames = 0, reports = 0;
    bool cameraLogged = false;
};
std::mutex gCameraMutex;
CameraState* gCamera = nullptr;                      // made with the hooks, never freed
std::atomic<bool> gCameraRead{false};                // SetCameraRead
std::atomic<bool> gCameraTrusted{true};              // SetCameraTrusted: the camera's offset may go to DLSS
std::atomic<uint64_t> gCameraVersion{1};             // moves on whenever the place changes (ListState::cameraVersion)

bool SameCameraPlace(const CameraPlace& a, const CameraPlace& b) noexcept
{
    return a.signature == b.signature && a.parameter == b.parameter && a.slot == b.slot && a.source == b.source
        && a.offset == b.offset && a.columns == b.columns;
}

const wchar_t* CameraSourceName(CameraSource source) noexcept
{
    return source == CameraSource::eRootBuffer ? L"root constant buffer" : source == CameraSource::eTableBuffer
        ? L"constant buffer in a descriptor table" : L"root constants";
}

// Under gCameraMutex: everything found goes with the device.
void ResetCameraLocked(CameraState& c) noexcept
{
    c.place = CameraPlace{};
    c.frame = c.lookedFrame = c.candidatesFrame = c.foundFrame = 0;
    c.seenCount = c.candidateCount = c.foundCount = 0;
    c.last = live_policy::SceneCamera{};
    c.lastFrame = c.pickedFrame = c.cameraFrame = 0;
    c.jitterAt = c.jitterCount = 0;
    c.searchFrames = c.missFrames = 0;
    gCameraVersion.fetch_add(1, std::memory_order_acq_rel);
}

// Under gCameraMutex: a camera read at the frame's draws into the scene's depth (not found: the place held none).
void NoteCameraLocked(CameraState& c, uint64_t now, const live_policy::SceneCamera& camera, uint32_t draws) noexcept
{
    if (c.frame != now)
    {
        c.frame = now;
        c.seenCount = 0;
    }
    c.lookedFrame = now;
    ++c.looks;
    if (!camera.found)
    {
        ++c.unreadable;
        return;
    }
    ++c.reads;
    for (uint32_t index = 0; index < c.seenCount; ++index)
        if (live_policy::SameSceneCamera(c.seen[index], camera)) {
            c.seenDraws[index] += draws;
            return;
        }
    if (c.seenCount < kCameraSeen)
    {
        c.seen[c.seenCount] = camera;
        c.seenDraws[c.seenCount] = draws;
        ++c.seenCount;
    }
}

// Under gCameraMutex: the camera that drew the most of the frame's depth (the first on a tie).
const live_policy::SceneCamera* BestCameraLocked(const CameraState& c) noexcept
{
    if (!c.seenCount) return nullptr;
    uint32_t best = 0;
    for (uint32_t index = 1; index < c.seenCount; ++index)
        if (c.seenDraws[index] > c.seenDraws[best]) best = index;
    return &c.seen[best];
}

// Under gCameraMutex: whether the game's camera has been jittered lately (an offset that moves from frame to frame).
bool JitteringLocked(const CameraState& c) noexcept
{
    if (c.jitterCount < 4) return false;
    float lowX = 1.0f, highX = -1.0f, lowY = 1.0f, highY = -1.0f;
    for (uint32_t index = 0; index < c.jitterCount; ++index)
    {
        lowX = (std::min)(lowX, c.jitter[index][0]);
        highX = (std::max)(highX, c.jitter[index][0]);
        lowY = (std::min)(lowY, c.jitter[index][1]);
        highY = (std::max)(highY, c.jitter[index][1]);
    }
    return highX - lowX > 0.02f || highY - lowY > 0.02f;
}

// Forward: with the anti-aliasing pass's reads below.
bool TableView(const ListState& state, uint64_t table, uint32_t offset, BindingView& view) noexcept;

// The GPU address of the constant buffer at a root parameter (eRootBuffer), or at a descriptor of its table (eTableBuffer).
uint64_t CameraAddress(const ListState& state, const RootState& root, uint32_t parameter, CameraSource source, uint32_t slot) noexcept
{
    if (source == CameraSource::eRootBuffer) return root.values[parameter];
    if (source != CameraSource::eTableBuffer) return 0;
    BindingView view;
    if (!TableView(state, root.values[parameter], slot, view) || view.kind != Binding::eConstants) return 0;
    return view.address;
}

// While the place is not known: what a batch of draws into the scene's depth binds for the vertex stage, noted as the
// frame's candidates.
void NoteCameraCandidates(const ListState& state, const RootState& root, uint64_t now, uint32_t draws) noexcept
{
    CameraCandidate found[12];
    uint32_t count = 0;
    const d3d12_bindings::RootLayout& layout = *root.layout;
    const uint32_t parameters = uint32_t((std::min)(layout.parameters.size(), size_t(kMaxRootParameters)));
    for (uint32_t index = 0; index < parameters && count < std::size(found); ++index)
    {
        if (!(root.set & (uint64_t(1) << index))) continue;
        const d3d12_bindings::RootParameter& parameter = layout.parameters[index];
        if (parameter.visibility != D3D12_SHADER_VISIBILITY_ALL && parameter.visibility != D3D12_SHADER_VISIBILITY_VERTEX) continue;
        if (parameter.type == d3d12_bindings::Parameter::eConstantBuffer)
        {
            if (!root.values[index]) continue;
            CameraCandidate& candidate = found[count++];
            candidate.signature = root.signature;
            candidate.parameter = index;
            candidate.source = CameraSource::eRootBuffer;
            candidate.address = root.values[index];
        }
        else if (parameter.type == d3d12_bindings::Parameter::eConstants)
        {
            if (parameter.values < 16 || uint64_t(parameter.valueOffset) + parameter.values > kMaxRootValues) continue;
            CameraCandidate& candidate = found[count++];
            candidate.signature = root.signature;
            candidate.parameter = index;
            candidate.source = CameraSource::eRootConstants;
            candidate.constantCount = parameter.values;
            std::memcpy(candidate.constants, root.constants + parameter.valueOffset, size_t(parameter.values) * sizeof(float));
        }
        else if (parameter.type == d3d12_bindings::Parameter::eTable)
        {
            const uint32_t end = (std::min)(parameter.firstRange + parameter.rangeCount, uint32_t(layout.ranges.size()));
            for (uint32_t at = parameter.firstRange; at < end && count < std::size(found); ++at)
            {
                const d3d12_bindings::RootRange& range = layout.ranges[at];
                if (range.kind != d3d12_bindings::Register::eConstants) continue;
                for (uint32_t k = 0; k < range.count && k < 4 && count < std::size(found); ++k)
                {
                    BindingView view;
                    if (!TableView(state, root.values[index], range.offset + k, view) || view.kind != Binding::eConstants || !view.address)
                        continue;
                    CameraCandidate& candidate = found[count++];
                    candidate.signature = root.signature;
                    candidate.parameter = index;
                    candidate.slot = range.offset + k;
                    candidate.source = CameraSource::eTableBuffer;
                    candidate.address = view.address;
                    candidate.bytes = view.bytes;
                }
            }
        }
    }
    if (!count) return;
    std::lock_guard lock(gCameraMutex);
    CameraState& c = *gCamera;
    if (c.candidatesFrame != now)
    {
        c.candidatesFrame = now;
        c.candidateCount = 0;
    }
    for (uint32_t index = 0; index < count; ++index)
    {
        const CameraCandidate& seen = found[index];
        bool merged = false;
        for (uint32_t at = 0; at < c.candidateCount && !merged; ++at)
        {
            CameraCandidate& kept = c.candidates[at];
            if (kept.signature != seen.signature || kept.parameter != seen.parameter || kept.slot != seen.slot || kept.source != seen.source)
                continue;
            const uint32_t earlier = kept.draws;
            kept = seen;
            kept.draws = earlier + draws;
            merged = true;
        }
        if (!merged && c.candidateCount < kCameraCandidates)
        {
            c.candidates[c.candidateCount] = seen;
            c.candidates[c.candidateCount].draws = draws;
            ++c.candidateCount;
        }
    }
}

// A batch of `draws` draws on a list's scene depth (OnDraw, while the camera is read): the camera at its place, read
// once a list a frame and again where its address changes; or, while the place is not known, what they bind.
void CameraOnDraw(ListState& state, uint32_t draws) noexcept
try
{
    if (!gCamera || state.depth < 0 || size_t(state.depth) >= state.targets.size()) return;
    const uint64_t scene = gSceneDepth.load(std::memory_order_acquire);
    const ViewEntry& target = state.targets[size_t(state.depth)];
    if (!scene || target.key != scene) return;
    const RootState& root = state.graphics;
    if (!root.layout || !root.signature) return;
    const uint64_t now = gRecordFrame.load(std::memory_order_acquire);
    if (state.cameraFrame != now)
    {
        state.cameraFrame = now;
        state.cameraAddress = 0;
        state.cameraNoted = 0;
    }
    if (state.cameraVersion != gCameraVersion.load(std::memory_order_acquire))
    {
        std::lock_guard lock(gCameraMutex);
        state.cameraPlace = gCamera->place;
        state.cameraVersion = gCameraVersion.load(std::memory_order_acquire);
    }
    const CameraPlace& place = state.cameraPlace;
    if (!place.found)
    {
        if (state.cameraNoted >= kCameraListNotes) return;
        ++state.cameraNoted;
        NoteCameraCandidates(state, root, now, draws);
        return;
    }
    if (root.signature != place.signature || place.parameter >= root.layout->parameters.size()
        || !(root.set & (uint64_t(1) << place.parameter)))
        return;
    float values[16]{};
    uint64_t identity = 0;
    bool readable = true;
    if (place.source == CameraSource::eRootConstants)
    {
        const d3d12_bindings::RootParameter& parameter = root.layout->parameters[place.parameter];
        const uint64_t first = uint64_t(parameter.valueOffset) + place.offset;
        if (uint64_t(place.offset) + 16 > parameter.values || first + 16 > kMaxRootValues) return;
        std::memcpy(values, root.constants + first, sizeof(values));
        // FNV-1a of the 16 values: what tells a new camera from the one read last.
        identity = 14695981039346656037ull;
        for (uint32_t at = 0; at < 16; ++at) identity = (identity ^ root.constants[first + at]) * 1099511628211ull;
        identity |= 1;
        if (identity == state.cameraAddress) return;
    }
    else
    {
        const uint64_t address = CameraAddress(state, root, place.parameter, place.source, place.slot);
        if (!address) return;
        identity = address + uint64_t(place.offset) * 4;
        if (identity == state.cameraAddress) return;
        readable = ReadMapped(identity, uint32_t(sizeof(values)), values) == sizeof(values);
    }
    state.cameraAddress = identity;
    const live_policy::SceneCamera camera = readable
        ? live_policy::SceneCameraAt(values, 16, 0, place.columns, target.Width(), target.Height()) : live_policy::SceneCamera{};
    std::lock_guard lock(gCameraMutex);
    NoteCameraLocked(*gCamera, now, camera, draws);
}
catch (...) {}

// gamecam.2: 64 floats of a candidate place as the log's lines ("scene camera dump: <what> ..."), what it holds where the
// search finds no camera there, or a camera that turns out not to be the game's.
void DumpCameraPlace(const CameraCandidate& place, const wchar_t* what) noexcept
{
    float shown[64]{};
    uint32_t floats = 0;
    if (place.source == CameraSource::eRootConstants)
    {
        floats = (std::min)(place.constantCount, 64u);
        std::memcpy(shown, place.constants, size_t(floats) * sizeof(float));
    }
    else
    {
        const uint32_t most = place.bytes ? (std::min)(place.bytes, uint32_t(sizeof(shown))) : uint32_t(sizeof(shown));
        floats = ReadMapped(place.address, most, shown) / 4;
    }
    for (uint32_t from = 0; from < floats; from += 16)
    {
        wchar_t line[480]{};
        int length = swprintf_s(line, L"scene camera dump: %ls (a %ls, parameter %u slot %u, %u draws), floats %u-%u:", what,
            CameraSourceName(place.source), place.parameter, place.slot, place.draws, from, (std::min)(from + 16, floats) - 1);
        for (uint32_t at = from; at < from + 16 && at < floats && length > 0 && length < 460; ++at)
            length += swprintf_s(line + length, std::size(line) - size_t(length), L" %.6g", double(shown[at]));
        LogLine(L"%ls", line);
    }
}

// Under gCameraMutex, at Capture while the place is not known: the frame's most-drawn candidates read, and every camera
// in them found (live_policy::FindSceneCameras). A camera equal to one the search found a frame before at another place
// is the frame before's, kept for motion vectors: never the frame's own. The most-drawn of the rest, once a frame before
// was searched too, is the place from now on, and this frame's camera.
void IdentifyCameraLocked(CameraState& c, uint64_t now, uint32_t width, uint32_t height) noexcept
{
    if (c.place.found || c.candidatesFrame != now || !c.candidateCount || !width || !height) return;
    ++c.searches;
    uint32_t order[kCameraCandidates]{};
    for (uint32_t index = 0; index < c.candidateCount; ++index) order[index] = index;
    for (uint32_t index = 1; index < c.candidateCount; ++index)
        for (uint32_t at = index; at > 0 && c.candidates[order[at]].draws > c.candidates[order[at - 1]].draws; --at)
            std::swap(order[at], order[at - 1]);
    CameraPlace places[kCameraFound];
    live_policy::SceneCamera cameras[kCameraFound];
    uint32_t draws[kCameraFound]{};
    uint32_t candidateOf[kCameraFound]{};
    uint32_t count = 0;
    static float values[kCameraReadFloats];   // under gCameraMutex
    for (uint32_t rank = 0; rank < c.candidateCount && rank < kCameraIdentify && count < kCameraFound; ++rank)
    {
        const CameraCandidate& candidate = c.candidates[order[rank]];
        uint32_t floats = 0;
        if (candidate.source == CameraSource::eRootConstants)
        {
            floats = (std::min)(candidate.constantCount, kCameraReadFloats);
            std::memcpy(values, candidate.constants, size_t(floats) * sizeof(float));
        }
        else
        {
            const uint32_t most = candidate.bytes ? (std::min)(candidate.bytes, kCameraReadFloats * 4) : kCameraReadFloats * 4;
            floats = ReadMapped(candidate.address, most, values) / 4;
        }
        live_policy::SceneCamera inside[4];
        const uint32_t many = live_policy::FindSceneCameras(values, floats, width, height, inside, uint32_t(std::size(inside)));
        for (uint32_t at = 0; at < many && count < kCameraFound; ++at)
        {
            CameraPlace& place = places[count];
            place.found = true;
            place.signature = candidate.signature;
            place.parameter = candidate.parameter;
            place.slot = candidate.slot;
            place.source = candidate.source;
            place.offset = inside[at].offset;
            place.columns = inside[at].columns;
            cameras[count] = inside[at];
            draws[count] = candidate.draws;
            candidateOf[count] = order[rank];
            ++count;
        }
    }
    const bool before = c.foundFrame + 1 == now && c.foundCount;
    int best = -1;
    for (uint32_t index = 0; index < count; ++index)
    {
        bool kept = false;
        for (uint32_t at = 0; before && at < c.foundCount && !kept; ++at)
            kept = live_policy::SameSceneCamera(cameras[index], c.foundCameras[at]) && !SameCameraPlace(places[index], c.foundPlaces[at]);
        if (!kept && (best < 0 || draws[index] > draws[uint32_t(best)])) best = int(index);
    }
    c.foundFrame = now;
    c.foundCount = count;
    for (uint32_t index = 0; index < count; ++index)
    {
        c.foundPlaces[index] = places[index];
        c.foundCameras[index] = cameras[index];
    }
    if (!count)
    {
        if (++c.searchFrames < kCameraSearchFrames || c.reports >= kCameraReports) return;
        c.searchFrames = 0;
        ++c.reports;
        const CameraCandidate& top = c.candidates[order[0]];
        size_t mappedCount = 0;
        AcquireSRWLockShared(&gMappedLock);
        mappedCount = gMapped ? gMapped->size() : 0;
        ReleaseSRWLockShared(&gMappedLock);
        LogLine(L"scene camera not found in what the scene's depth draws bind for the vertex stage over %u frames (%u places "
            L"this frame, the most drawn a %ls, parameter %u slot %u, %u draws, %u bytes; upload buffers mapped %zu); the fill "
            L"keeps fitting the camera, the search goes on", kCameraSearchFrames, c.candidateCount, CameraSourceName(top.source),
            top.parameter, top.slot, top.draws, top.bytes, mappedCount);
        // gamecam.2: the first report shows 64 floats of each of the most drawn places (where a game keeps its camera in
        // a form the shape test does not know, it shows); the second the most drawn one's.
        if (c.reports <= 2)
        {
            const uint32_t shownPlaces = c.reports == 1 ? (std::min)(c.candidateCount, kCameraIdentify) : 1u;
            for (uint32_t rank = 0; rank < shownPlaces; ++rank)
            {
                wchar_t what[32]{};
                swprintf_s(what, L"place %u", rank + 1);
                DumpCameraPlace(c.candidates[order[rank]], what);
            }
        }
        return;
    }
    if (best < 0 || !before) return;
    const live_policy::SceneCamera& chosen = cameras[uint32_t(best)];
    c.place = places[uint32_t(best)];
    c.searchFrames = 0;
    ++c.identified;
    gCameraVersion.fetch_add(1, std::memory_order_acq_rel);
    LogLine(L"scene camera found: a %ls (root parameter %u, descriptor %u) of the scene's depth draws holds the game's camera at "
        L"float %u (%ls), vertical field of view %.2f deg, pixels %.3f of square, jitter (%.4f, %.4f) px of the scene's %ux%u as "
        L"stored; %u camera(s) in the %u most drawn places; the fill, the generator and the anti-aliasing pass get it from the "
        L"next frame on", CameraSourceName(c.place.source), c.place.parameter, c.place.slot, c.place.offset,
        c.place.columns ? L"by columns" : L"by rows", live_policy::CameraFovDegrees(chosen), chosen.pixelShape,
        double(chosen.jitterX), double(chosen.jitterY), width, height, count,
        (std::min)(c.candidateCount, kCameraIdentify));
    // gamecam.2: what the place holds beside the camera, the first two times one is found (Elden Ring's first was none).
    if (c.identified <= 2)
        DumpCameraPlace(c.candidates[candidateOf[uint32_t(best)]], L"the camera's place");
    // This frame's camera is that one.
    if (c.frame != now)
    {
        c.frame = now;
        c.seenCount = 0;
    }
    if (!c.seenCount)
    {
        c.seen[0] = chosen;
        c.seenDraws[0] = draws[uint32_t(best)];
        c.seenCount = 1;
        c.lookedFrame = now;
    }
}

// Under gCameraMutex, at Capture: the frame's camera, its ClipToPrevClip against the frame before's (camera,
// cameraFrame), and its jitter into the history. A place that held no camera for kCameraLostFrames frames of the
// scene's draws is searched for afresh.
void PickCameraLocked(CameraState& c, uint64_t now) noexcept
{
    if (c.pickedFrame == now) return;
    c.pickedFrame = now;
    const live_policy::SceneCamera* const best = c.frame == now ? BestCameraLocked(c) : nullptr;
    if (!best)
    {
        if (c.place.found && c.lookedFrame == now && ++c.missFrames >= kCameraLostFrames)
        {
            LogLine(L"scene camera lost: its place (a %ls, root parameter %u, descriptor %u, float %u) held no camera for %u frames "
                L"of the scene's draws; searched for afresh", CameraSourceName(c.place.source), c.place.parameter, c.place.slot,
                c.place.offset, c.missFrames);
            ++c.lost;
            c.place = CameraPlace{};
            c.missFrames = 0;
            gCameraVersion.fetch_add(1, std::memory_order_acq_rel);
        }
        return;
    }
    c.missFrames = 0;
    ++c.frames;
    if (c.seenCount > 1) ++c.several;
    if (c.last.found && c.lastFrame + 1 == now)
    {
        if (live_policy::CameraClipToPrevClip(c.last, *best, c.camera))
        {
            c.cameraFrame = now;
            ++c.cameras;
            if (!c.cameraLogged)
            {
                c.cameraLogged = true;
                const float* const m = c.camera;
                LogLine(L"scene camera: ClipToPrevClip, first frame (as the depth is stored): x' = (%.5f %.5f %.5f %.5f) y' = "
                    L"(%.5f %.5f %.5f %.5f) w = (%.5f %.5f %.5f 1)", double(m[0]), double(m[1]), double(m[2]), double(m[3]),
                    double(m[4]), double(m[5]), double(m[6]), double(m[7]), double(m[8]), double(m[9]), double(m[10]));
            }
        }
        else ++c.refused;
    }
    c.last = *best;
    c.lastFrame = now;
    c.jitter[c.jitterAt % kCameraJitterFrames][0] = best->jitterX;
    c.jitter[c.jitterAt % kCameraJitterFrames][1] = best->jitterY;
    ++c.jitterAt;
    if (c.jitterCount < kCameraJitterFrames) ++c.jitterCount;
}

// The anti-aliasing pass of frame `now` (TakePass), where the game's constants told no offset: the offset this frame's
// camera was drawn with, read at the depth draws before the pass, stated as the capture states an offset (as the game
// stores it: the picture moved by the opposite, and DLSS is told the picture's own move, as with the feed's own jitter).
// Only for a camera that has been jittered lately: one that never is leaves the pass to the game.
bool CameraJitterNow(uint64_t now, float& x, float& y) noexcept
try
{
    if (!gCameraRead.load(std::memory_order_acquire) || !gCameraTrusted.load(std::memory_order_acquire) || !gCamera)
        return false;
    std::lock_guard lock(gCameraMutex);
    CameraState& c = *gCamera;
    const live_policy::SceneCamera* const best = c.place.found && c.frame == now ? BestCameraLocked(c) : nullptr;
    if (!best || !JitteringLocked(c)) return false;
    x = -best->jitterX;
    y = -best->jitterY;
    ++c.taaJitters;
    return true;
}
catch (...)
{
    return false;
}

// At Capture: the game's camera for this frame into `out` (gameCamera, in the depth's own rows), where nothing gave one.
void CaptureCamera(live::SceneCapture& out) noexcept
try
{
    if (!gCamera || !gCameraRead.load(std::memory_order_acquire) || !out.depthWidth || !out.depthHeight) return;
    const uint64_t now = gRecordFrame.load(std::memory_order_acquire);
    std::lock_guard lock(gCameraMutex);
    CameraState& c = *gCamera;
    IdentifyCameraLocked(c, now, out.depthWidth, out.depthHeight);
    PickCameraLocked(c, now);
    if (c.cameraFrame == now && !out.gameCameraKnown)
    {
        out.gameCameraKnown = true;
        out.gameCameraStored = true;
        std::memcpy(out.gameCamera, c.camera, sizeof(out.gameCamera));
    }
}
catch (...) {}

// Copy only from an explicit, completed transition seen on this direct
// list. Never infer a layout from a descriptor or insert inside a pass.
ID3D12Resource* SaveImage(ID3D12GraphicsCommandList* list, ListState& state, ID3D12Resource* source,
    DXGI_FORMAT format, bool depth, bool display, const Shape* shape) noexcept
{
    if (!list || !source || !state.direct || state.bundled || state.inPass || state.predicated || state.overflowed
        || state.epoch != gEpoch.load(std::memory_order_acquire)) return nullptr;
    const auto found = state.states.find(source);
    const auto required = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (found == state.states.end() || found->second != uint32_t(required)) return nullptr;
    InsideScope inside;
    if (!SafeAddRef(source)) return nullptr;
    ComPtr<ID3D12Resource> held, saved;
    held.Attach(source);
    ComPtr<ID3D12Device> device, listDevice;
    D3D12_RESOURCE_DESC src{};
    if (!SafeDescribe(source,src) || (shape && !(ShapeOf(src) == *shape))
        || (display && (src.MipLevels != 1 || layers::Storage(src.Format) != format
            || !layers::Full(state.outputViewport,uint32_t(src.Width),src.Height)))
        || !OwnerDevice(source, device) || device.Get() != gDevice.load(std::memory_order_acquire)
        || FAILED(list->GetDevice(IID_PPV_ARGS(&listDevice))) || listDevice.Get() != device.Get()
        || !snapshot::Get(device.Get(),source,src,format,depth,display,saved)) return nullptr;
    snapshot::Record(list,source,saved.Get(),required);
    return saved.Get();
}

void KeepAttachment(ID3D12GraphicsCommandList* list, ListState& state, int32_t index)
{
    if (index < 0 || size_t(index) >= state.targets.size() || !state.direct || state.inPass
        || !gEffects.load(std::memory_order_relaxed)) return;
    const auto& view = state.targets[size_t(index)];
    const bool depth = view.kind == Kind::eDepth;
    if (!view.SingleBase()) return; // snapshots are attached to a single base image
    if ((!depth && view.kind != Kind::eVelocity) || !view.key || view.readOnly || IsOutput(view.resource)) return;
    const unsigned slot = depth ? 0u : 1u;
    if (state.kept[slot].object) return;
    {
        SrwShared guard(gPicksLock);
        const auto& pick = depth ? gDepthShape : gVelocityShape;
        if (pick.key != view.key || pick.resource != view.resource) return;
    }
    // A list can clear the same target repeatedly. An opening clear, a
    // discard or a second view is not permission to reuse old pixels.
    uint32_t draws = 0;
    for (auto it = state.events.rbegin(); it != state.events.rend(); ++it) {
        const auto& event = *it;
        if (event.kind == EventKind::eGone && (!event.subject || event.subject == Subject(view.resource))) break;
        if (event.subject != uint64_t(index)) continue;
        if (event.kind == EventKind::eClear || event.kind == EventKind::eWipe || event.kind == EventKind::eDiscard) break;
        if (event.kind == EventKind::eWrite) draws += event.value;
    }
    if (draws < (depth ? live_policy::kMinSceneDraws : 1u)) return;
    DXGI_FORMAT fmt = depth ? live_policy::DepthCopyFormat(view.shape.format) : view.viewFormat;
    if (!depth && (ColorFamily(fmt) == DXGI_FORMAT_UNKNOWN || ColorFamily(fmt) != ColorFamily(view.shape.format))) return;
    if (auto* image = SaveImage(list,state,view.resource,fmt,depth,false,&view.shape)) {
        state.kept[slot] = {image,view.key};
        Push(state,EventKind::eKeep,slot,uint64_t(index));
    }
}

void OutputDraw(ID3D12GraphicsCommandList* list, ListState& state, UINT vertices, UINT instances) noexcept
{
    state.outputTouched = true;
    const auto& first = state.colours[0];
    auto* const target = state.boundOutput;
    const auto* info = state.pipelineKnown && state.pipeline ? FindPipeline(state.pipeline) : nullptr;
    if (!info || !vertices || !instances || state.inPass || state.bundled || state.predicated
        || first.resource != target || state.handles[8] || !first.whole || first.simultaneous
        || !layers::Full(state.outputViewport,first.width,first.height)) {
        state.overlay.Clear();
        return;
    }
    if (state.overlay.Observe(reinterpret_cast<uintptr_t>(target),info->blend,vertices,instances) != layers::Step::Save) return;
    const DXGI_FORMAT format = layers::Storage(first.format);
    if (format == DXGI_FORMAT_UNKNOWN || format != layers::Storage(first.viewFormat)) return;
    state.layerCopy = SaveImage(list,state,target,format,false,true,nullptr);
    state.overlay.saved = state.layerCopy != nullptr;
}

inline void OnDraw(ID3D12GraphicsCommandList* list, uint32_t count, UINT vertices = 0, UINT instances = 0) noexcept
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    state->pendingDraws += count;
    if (state->boundOutput) OutputDraw(list,*state,vertices,instances);
    if (!state->colourNoted && gEffects.load(std::memory_order_relaxed)) NoteColourTargets(*state);
    // gamecam.1: the game's camera at the scene's depth draws.
    if (gCameraRead.load(std::memory_order_relaxed) && state->depth >= 0) CameraOnDraw(*state, count);
}

void OnBind(const void* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles, BOOL singleRange, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) noexcept
try
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    SIZE_T next[9]{};
    const UINT limit = handles ? std::min<UINT>(count, 8) : 0;
    const SIZE_T increment = gRtvIncrement.load(std::memory_order_relaxed);
    for (UINT slot = 0; slot < limit; ++slot) next[slot] = singleRange ? handles[0].ptr + SIZE_T(slot) * increment : handles[slot].ptr;
    next[8] = depth ? depth->ptr : 0;
    const uint64_t generation = gViewGeneration.load(std::memory_order_acquire);
    if (generation == state->boundGeneration && !std::memcmp(next, state->handles, sizeof(next))) return;

    Flush(*state);
    std::memcpy(state->handles, next, sizeof(next));
    state->boundGeneration = generation;
    state->depth = -1;
    state->depthUnknown = false;
    state->velocityCount = 0;
    state->colourNoted = false;
    ViewEntry view;
    for (int slot = 0; slot < 8; ++slot)
        if (next[slot] && Lookup(*state, next[slot], view) && view.kind == Kind::eVelocity) AddVelocity(*state, TargetIndex(*state, view));
    state->colours = {};
    if (gEffects.load(std::memory_order_relaxed))
        for (UINT slot = 0; slot < limit; ++slot) LookupBinding(next[slot],UINT(increment),state->colours[slot]);
    state->boundOutput = nullptr;
    for (UINT slot = 0; slot < limit; ++slot) if (IsOutput(state->colours[slot].resource)) {
        if (limit == 1 && !next[8]) state->boundOutput = state->colours[slot].resource;
        else { state->outputTouched = true; state->overlay.Clear(); }
    }
    if (!next[8]) return;
    if (!Lookup(*state, next[8], view)) state->depthUnknown = true;
    else if (view.kind == Kind::eDepth && !view.readOnly) state->depth = TargetIndex(*state, view);
}
catch (...) {}

void OnClearDepth(ID3D12GraphicsCommandList* list, SIZE_T handle, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT rects) noexcept
try
{
    if (!(UINT(flags) & UINT(D3D12_CLEAR_FLAG_DEPTH))) return;
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    ViewEntry view;
    if (!Lookup(*state, handle, view) || view.kind != Kind::eDepth) return;
    const int32_t index = TargetIndex(*state, view);
    if (index < 0) return;
    Flush(*state);
    if (!rects) KeepAttachment(list,*state,index);
    uint32_t bits = 0;
    std::memcpy(&bits, &depth, sizeof(bits));
    // A clear of some rectangles says what state it needs and nothing about the contents as a whole.
    if (rects) Push(*state, EventKind::eWrite, 0, uint64_t(index));
    else Push(*state, EventKind::eClear, bits, uint64_t(index));
}
catch (...) {}

// Only the first subresource is followed: mip 0 of the depth plane, or of the one colour plane.
void OnBarriers(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) noexcept
try
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen || !barriers) return;
    // Every texture's state as this list's own barriers leave it, while the feed watches the game's passes
    // (d3d12taa.1: the picture a left-out pass is copied from).
    const bool watching = gEffects.load(std::memory_order_relaxed) != 0;
    for (UINT index = 0; index < count; ++index)
    {
        const D3D12_RESOURCE_BARRIER& barrier = barriers[index];
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
        {
            const D3D12_RESOURCE_TRANSITION_BARRIER& transition = barrier.Transition;
            if (watching && transition.pResource && (transition.Subresource == 0 || transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
            {
                if (UINT(barrier.Flags) & UINT(D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) state->states.erase(transition.pResource);
                else if (state->states.size() < kMaxListEvents) state->states[transition.pResource] = uint32_t(transition.StateAfter);
                else { state->overflowed = true; state->states.clear(); return; }
            }
            if (!Interesting(transition.pResource)) continue;

            Flush(*state);
            if (UINT(barrier.Flags) & UINT(D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY))
                Push(*state, EventKind::eSplit, 0, Subject(transition.pResource), transition.Subresource);
            else Push(*state, EventKind::eBarrier, uint32_t(transition.StateAfter), Subject(transition.pResource), transition.Subresource);
        }
        else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            ID3D12Resource* before = barrier.Aliasing.pResourceBefore;
            ID3D12Resource* after = barrier.Aliasing.pResourceAfter;
            if (BuiltUpscaler& built = state->built; built.stage && after)
            {
                const order::Placement taken = PlacementOf(after);
                for (ID3D12Resource* const held : {built.color, built.depth, built.motion})
                    if (held && held != after && !order::Apart(PlacementOf(held), taken)) built.lost = true;
            }
            // MFG Unlock: DLSS-G records barriers that name nothing, on compute lists of a queue of its own, while
            // the game draws its next frame. Taken as "every target is gone", they dropped the depth of many frames.
            if (!before && !after && !state->direct) continue;
            Flush(*state);
            // V1.8.1: with no texture going out named, what is lost is what shares the memory of the one coming in.
            const order::Placement place = before ? order::Placement{} : PlacementOf(after);
            if ((!before && !place.Known()) || IsOutput(before) || IsOutput(after)) {
                state->outputTouched = true;
                state->overlay.Clear();
            }
            // This callback precedes the entire barrier array. No earlier
            // transition in this array has actually run at the injection point.
            if (!index && before && Interesting(before)) for (size_t i = 0; i < state->targets.size(); ++i)
                if (state->targets[i].resource == before) KeepAttachment(list,*state,int32_t(i));
            if (before) {
                if (Interesting(before)) Push(*state, EventKind::eGone, 0, Subject(before));
            } else {
                if (place.Known()) state->aliases.push_back(place);
                Push(*state, EventKind::eGone, place.Known() ? uint32_t(state->aliases.size()) : 0u, 0);
            }
            if (after && Interesting(after)) Push(*state, EventKind::eGone, 0, Subject(after));
            // V1.8.1: a texture goes out unnamed when only the one coming in is. The game cannot read it again before a
            // barrier brings it back in, so what it does read keeps its state and its place in the trace.
            if (!before && !after) { state->states.clear(); state->trace.Invalidate("aliasing"); }
            else if (before) {
                state->states.erase(before);
                state->trace.Transfer(Subject(before), 0, graph::Kind::Clear);
            }
            if (after) state->trace.Transfer(Subject(after), 0, graph::Kind::Clear);
            state->states.erase(after);
        }
    }
}
catch (...) {}

// A legacy transition cannot restore a non-common enhanced layout. Keep the exact
// transition of the one subresource we sample, including the split/discard information.
void OnEnhancedBarrier(const void* list, UINT32 groups, const D3D12_BARRIER_GROUP* barriers) noexcept
try
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen || !barriers) return;
    for (UINT32 group = 0; group < groups; ++group)
    {
        state->enhancedBarriers += barriers[group].NumBarriers;
        if (barriers[group].Type != D3D12_BARRIER_TYPE_TEXTURE || !barriers[group].pTextureBarriers) continue;
        for (UINT32 index = 0; index < barriers[group].NumBarriers; ++index)
        {
            const auto& transition = barriers[group].pTextureBarriers[index];
            ID3D12Resource* const resource = transition.pResource;
            if (!resource) continue;
            if (order::IncludesBase(transition.Subresources)) {
                state->states.erase(resource);
                if ((transition.Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD)
                    || transition.LayoutBefore == D3D12_BARRIER_LAYOUT_UNDEFINED) {
                    state->trace.Transfer(Subject(resource), 0, graph::Kind::Clear);
                    if (IsOutput(resource)) { state->outputTouched = true; state->overlay.Clear(); }
                }
            }
            if (!Interesting(resource)) continue;
            Flush(*state);
            if (state->layouts.size() >= kMaxListEvents) { state->overflowed = true; return; }
            state->layouts.push_back(order::Layout::Read(transition));
            Push(*state, EventKind::eEnhanced, uint32_t(state->layouts.size() - 1), Subject(resource));
        }
    }
}
catch (...) { if (ListState* state = FindList(list)) state->overflowed = true; }

void OnDiscardResource(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, const D3D12_DISCARD_REGION* region) noexcept
try
{
    if (!resource || (region && !region->NumSubresources)) return;
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    Flush(*state);
    const UINT first = region ? region->FirstSubresource : 0;
    if (!first) {
        if (IsOutput(resource)) { state->outputTouched = true; state->overlay.Clear(); }
        state->trace.Transfer(Subject(resource), 0, graph::Kind::Clear);
    }
    if (!Interesting(resource)) return;
    if (!first && (!region || !region->NumRects))
        for (size_t i = 0; i < state->targets.size(); ++i)
            if (state->targets[i].resource == resource) KeepAttachment(list,*state,int32_t(i));
    // A partial discard invalidates that view too, but leaves adjacent views intact.
    if (region && region->NumSubresources <= 64) {
        for (UINT i = 0; i < region->NumSubresources; ++i)
            Push(*state, EventKind::eGone, 0, Subject(resource), first+i);
    } else Push(*state, EventKind::eGone, 0, Subject(resource));
}
catch (...) {}

// A render pass binds its targets and says what happens to their contents at both ends.
void OnRenderPassBegin(const void* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* targets,
    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth, D3D12_RENDER_PASS_FLAGS flags) noexcept
try
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    Flush(*state);
    Unbind(*state);
    state->inPass = true;
    state->passDiscardCount = 0;
    const UINT limit = targets ? std::min<UINT>(count, 8) : 0;
    ViewEntry view;
    for (UINT slot = 0; slot < limit; ++slot)
    {
        const SIZE_T handle = targets[slot].cpuDescriptor.ptr;
        state->handles[slot] = handle;
        if (gEffects.load(std::memory_order_relaxed))
            LookupBinding(handle,gRtvIncrement.load(std::memory_order_relaxed),state->colours[slot]);
        if (IsOutput(state->colours[slot].resource)) { state->outputTouched = true; state->overlay.Clear(); }
        const D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE begins = targets[slot].BeginningAccess.Type;
        if (begins == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS) continue;
        if (!handle || !Lookup(*state, handle, view) || view.kind != Kind::eVelocity) continue;
        const int32_t index = TargetIndex(*state, view);
        if (index < 0) continue;
        AddVelocity(*state, index);
        const bool reset = begins == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR || begins == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD;
        Push(*state, reset ? EventKind::eWipe : EventKind::eWrite, 0, uint64_t(index));
        if (targets[slot].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD && state->passDiscardCount < std::size(state->passDiscards))
            state->passDiscards[state->passDiscardCount++] = index;
    }
    state->boundGeneration = gViewGeneration.load(std::memory_order_acquire);
    if (!depth || !depth->cpuDescriptor.ptr) return;
    state->handles[8] = depth->cpuDescriptor.ptr;
    const D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE begins = depth->DepthBeginningAccess.Type;
    if (begins == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS) return;
    if (!Lookup(*state, depth->cpuDescriptor.ptr, view))
    {
        state->depthUnknown = true;
        return;
    }
    if (view.kind != Kind::eDepth || view.readOnly || (UINT(flags) & kPassReadOnlyDepth)) return;
    const int32_t index = TargetIndex(*state, view);
    state->depth = index;
    if (index < 0) return;
    if (begins == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
    {
        const FLOAT value = depth->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth;
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        Push(*state, EventKind::eClear, bits, uint64_t(index));
    }
    else Push(*state, begins == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD ? EventKind::eWipe : EventKind::eWrite, 0, uint64_t(index));
    if (depth->DepthEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD && state->passDiscardCount < std::size(state->passDiscards))
        state->passDiscards[state->passDiscardCount++] = index;
}
catch (...) {}

void OnRenderPassEnd(const void* list) noexcept
try
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    Flush(*state);
    for (uint32_t index = 0; index < state->passDiscardCount; ++index) Push(*state, EventKind::eDiscard, 0, uint64_t(state->passDiscards[index]));
    state->inPass = false;
    state->passDiscardCount = 0;
    Unbind(*state);
}
catch (...) {}

// ---- what a list's passes run with (d3d12taa.1) ----
inline ListState* OpenList(const void* list) noexcept
{
    ListState* const state = FindList(list);
    return state && state->phase == Phase::eOpen ? state : nullptr;
}

void OnSetPipeline(const void* list, ID3D12PipelineState* pipeline) noexcept
{
    if (ListState* const state = OpenList(list))
    {
        state->pipeline = pipeline;
        state->pipelineKnown = true;
    }
}

void OnSetHeaps(const void* list, UINT count, ID3D12DescriptorHeap* const* heaps) noexcept
try
{
    ListState* const state = OpenList(list);
    if (!state) return;
    ID3D12DescriptorHeap* next[2]{};
    const UINT limit = heaps ? (std::min)(count, 2u) : 0u;
    for (UINT index = 0; index < limit; ++index) next[index] = heaps[index];
    if (limit == state->heapCount && next[0] == state->heaps[0] && next[1] == state->heaps[1]) return;
    state->heaps[0] = next[0];
    state->heaps[1] = next[1];
    state->heapCount = limit;
    state->viewCpu = 0;
    state->viewGpu = state->viewBytes = 0;
    for (UINT index = 0; index < limit; ++index)
    {
        ID3D12DescriptorHeap* const heap = next[index];
        if (!heap) continue;
        const D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
        if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(UINT(desc.Flags) & UINT(D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))) continue;
        state->viewCpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
        state->viewGpu = heap->GetGPUDescriptorHandleForHeapStart().ptr;
        state->viewBytes = uint64_t(desc.NumDescriptors) * gViewIncrement.load(std::memory_order_relaxed);
    }
}
catch (...) {}

void OnSetRootSignature(const void* list, bool compute, const void* signature) noexcept
{
    ListState* const state = OpenList(list);
    if (!state) return;
    RootState& root = compute ? state->compute : state->graphics;
    // The same signature again keeps its arguments; another one starts without any.
    if (root.signature == signature) return;
    root = RootState{};
    root.signature = signature;
    root.layout = FindLayout(signature);
}

void OnSetRootValue(const void* list, bool compute, UINT index, uint64_t value) noexcept
{
    ListState* const state = OpenList(list);
    if (!state || index >= kMaxRootParameters) return;
    RootState& root = compute ? state->compute : state->graphics;
    root.values[index] = value;
    root.set |= uint64_t(1) << index;
}

void OnSetRootConstants(const void* list, bool compute, UINT index, UINT count, const void* data, UINT offset) noexcept
{
    ListState* const state = OpenList(list);
    if (!state || index >= kMaxRootParameters || !data) return;
    RootState& root = compute ? state->compute : state->graphics;
    root.set |= uint64_t(1) << index;
    if (!root.layout || index >= root.layout->parameters.size()) return;
    const d3d12_bindings::RootParameter& parameter = root.layout->parameters[index];
    if (parameter.type != d3d12_bindings::Parameter::eConstants) return;
    const uint32_t* const values = static_cast<const uint32_t*>(data);
    for (UINT at = 0; at < count; ++at)
    {
        const uint64_t within = uint64_t(offset) + at, slot = parameter.valueOffset + within;
        if (within >= parameter.values || slot >= kMaxRootValues) break;
        root.constants[slot] = values[at];
    }
}

// Save the unshifted game viewport with the draws that actually use it.
void ObserveViewport(ListState& state, const D3D12_VIEWPORT& view) noexcept
{
    const auto& old = state.outputViewport;
    if (old.TopLeftX == view.TopLeftX && old.TopLeftY == view.TopLeftY
        && old.Width == view.Width && old.Height == view.Height) return;
    try {
        Flush(state);
        Push(state, EventKind::eWindow, 0, live_policy::WindowVotes::Pack(view.TopLeftX,view.TopLeftY,view.Width,view.Height));
    } catch (...) { state.overflowed = true; }
    state.outputViewport = view;
    state.colourNoted = false;
}

void OnStateCleared(const void* list, ID3D12PipelineState* pipeline) noexcept
{
    if (ListState* const state = OpenList(list)) {
        try { Flush(*state); } catch (...) { state->overflowed = true; }
        Unbind(*state);
        ObserveViewport(*state, {});
        state->predicated = false;
        ForgetBindings(*state, pipeline);
    }
}

// A bundle may leave other arguments and another pipeline bound than the list's own.
void OnBundle(const void* list) noexcept
{
    if (ListState* const state = OpenList(list)) state->bundled = true;
}

// ---- ExecuteCommandLists: the notes become the frame's table, under the core mutex ----
constexpr int32_t kUnresolved = -2, kIgnored = -1, kOtherDepth = -3;

Tracked* FindTrackedLocked(Core& core, uint64_t key) noexcept
{
    if (!key) return nullptr;
    for (Tracked& target : core.tracked)
        if (!target.dead && target.view.key == key) return &target;
    return nullptr;
}

bool Affects(const Event& event, const ViewEntry& view, const ListState& list) noexcept
{
    if (event.kind == EventKind::eEnhanced)
        return event.value < list.layouts.size()
            && order::Includes(list.layouts[event.value].range, view.mip, view.slice, view.shape.mips);
    return event.sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || event.sub == view.Sub();
}

bool CopiedThisFrameLocked(const Core& core, uint64_t key) noexcept
{
    return (core.depth.copied && core.depth.key == key) || (core.velocity.copied && core.velocity.key == key)
        || (core.otherDepth.copied && core.otherDepth.key == key) || (core.otherVelocity.copied && core.otherVelocity.key == key);
}

// A change between Capture and the feed's own submission means the copy's barriers were recorded for a state the
// texture is no longer in. Nothing can be done about it here; Describe counts it.
void SetStateLocked(Core& core, Tracked& target, D3D12_RESOURCE_STATES state) noexcept
{
    if (core.captureOpen && (!target.stateKnown || target.state != state) && CopiedThisFrameLocked(core, target.view.key)) ++core.stats.races;
    target.stateKnown = true;
    target.state = state;
}

void UnknownLocked(Core& core, Tracked& target, Skip why) noexcept
{
    if (core.captureOpen && target.stateKnown && CopiedThisFrameLocked(core, target.view.key)) ++core.stats.races;
    target.stateKnown = false;
    target.layoutKnown = false;
    target.stateWhy = why;
}

// The entry for one of a list's targets, or why it has none.
int32_t TrackLocked(Core& core, const ViewEntry& view)
{
    for (size_t index = 0; index < core.tracked.size(); ++index)
    {
        Tracked& target = core.tracked[index];
        if (target.dead || target.view.key != view.key) continue;
        target.view = view;
        return int32_t(index);
    }
    if (!live_policy::SceneSized(view.Width(), view.Height(), core.outputWidth, core.outputHeight))
        return view.kind == Kind::eDepth ? kOtherDepth : kIgnored;
    if (core.tracked.size() >= kMaxTracked)
    {
        ++core.stats.refused;
        if (Once(kOnceTracked)) LogLine(L"more than %zu scene-sized targets in use: the rest are left out", kMaxTracked);
        return kIgnored;
    }
    // Whatever was at this address before is gone: the runtime does not hand out an address twice at once.
    for (Tracked& old : core.tracked)
        if (old.view.resource == view.resource && (old.view.key & kStorageMask) != (view.key & kStorageMask)) old.dead = true;
    Tracked fresh;
    fresh.view = view;
    fresh.lastFrame = core.frame;
    core.tracked.push_back(fresh);
    return int32_t(core.tracked.size() - 1);
}

void NoteOtherLocked(Core& core, const ViewEntry& view, uint32_t draws) noexcept
{
    for (OtherDepth& other : core.stats.other)
    {
        if (other.key && other.key != view.key) continue;
        other.key = view.key;
        other.width = view.Width();
        other.height = view.Height();
        other.draws += draws;
        return;
    }
}

// Our reference to a picked texture, taken while a list that writes to it is being submitted: the game has to keep
// it alive until that list has run.
void HoldPickLocked(Core& core, Tracked& target)
{
    Pick* const pick = target.view.key == core.depth.key ? &core.depth : target.view.key == core.velocity.key ? &core.velocity
        : target.view.key == core.otherDepth.key ? &core.otherDepth : target.view.key == core.otherVelocity.key ? &core.otherVelocity : nullptr;
    if (!pick || pick->held || target.foreign || !target.view.resource) return;
    ID3D12Resource* const resource = target.view.resource;
    if (!SafeAddRef(resource))
    {
        target.foreign = true;
        return;
    }
    ComPtr<ID3D12Resource> held;
    held.Attach(resource);
    D3D12_RESOURCE_DESC desc{};
    ComPtr<ID3D12Device> owner;
    if (!SafeDescribe(resource, desc) || !(ShapeOf(desc) == target.view.shape) || !OwnerDevice(resource, owner)
        || owner.Get() != core.device.Get())
    {
        target.foreign = true;   // `held` lets go of it again
        return;
    }
    pick->held = std::move(held);
}

// The target's contents start over: nothing has been drawn into them since, moved or not.
void Emptied(Tracked& target) noexcept
{
    target.tail = 0;
    target.windows = {};
    target.movedDraws = 0;
    target.jitter = 0;
    target.jitterMixed = false;
}

// The draws of the tail were not all recorded with one offset: more than one was used, or some were not moved.
bool MixedOffsets(const Tracked& target) noexcept
{
    return target.jitterMixed || (target.movedDraws != 0 && target.movedDraws < target.tail);
}

// The submission being merged uses the target. What it left behind is known only when it came after every earlier use:
// two threads inside ExecuteCommandLists at once put their work on the queue in either order. That matters to the
// targets both of them use and to no other (V1.8.1: a frame generator's own thread submits beside the game's all the
// time, and each such overlap used to lose the scene's depth for the frame).
void UseLocked(Core& core, Tracked& target) noexcept
{
    const order::Ticket now = core.submission;
    const bool known = now.queue < order::kQueues;
    if (known && now.queue == target.access.queue && now.value == target.access.value) return;
    if (known && (!target.access.value || core.ordering.Follows(now.queue, target.access, target.accessFrom)))
        target.accessFrom = now.value;
    else
    {
        // Between queues without a fence the frame's copy is refused and the state is still what the lists said.
        target.unorderedFrame = core.frame;
        if (!known || now.queue == target.access.queue) target.crossed = true;
        else target.accessFrom = now.value;
    }
    target.access = now;
}

// The submission being merged only reads the target (V1.8.1): nothing about the target changes, whatever the queues' order.
// The feed's copy comes after it (CopyRefusal). Counted as a use like the others, the depth that Unreal Engine 5 reads on
// both its queues at once was out of order in every frame.
void ReadLocked(Core& core, Tracked& target) noexcept
{
    if (core.submission.queue < order::kQueues) target.readers.Note(core.ordering, core.submission);
    else target.unorderedFrame = core.frame;
}

// `jitter`: what the list's viewports were moved by when it recorded the event (0: not moved).
void ApplyLocked(Core& core, Tracked& target, const Event& event, uint64_t jitter, uint64_t window, const ListState& list)
{
    if (event.kind == EventKind::eAccess) {
        ReadLocked(core, target);
        return;
    }
    UseLocked(core, target);
    const D3D12_RESOURCE_STATES writing = target.view.kind == Kind::eDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    switch (event.kind)
    {
    case EventKind::eKeep:
        // A later execution can overwrite a saved surface. Retire the
        // previous evidence even if this execution cannot be trusted.
        target.kept = {};
        if (event.value < std::size(list.kept) && target.tail && !target.discarded && target.stateKnown && !target.enhanced
            && target.state == writing && core.submission.queue == core.reader && target.unorderedFrame != core.frame) {
            const auto& kept = list.kept[event.value];
            if (kept.object && kept.key == target.view.key)
                target.kept = {kept.object,target.tail,target.jitter,target.movedDraws != 0,MixedOffsets(target),target.direction,
                    target.windows.Resolve(target.view.Width(),target.view.Height())};
        }
        break;
    case EventKind::eWrite:
        target.draws += event.value;
        target.tail += event.value;
        target.windows.Add(window,event.value);
        if (event.value) target.discarded = false;
        if (event.value && jitter && target.view.kind == Kind::eDepth)
        {
            if (target.movedDraws && target.jitter != jitter) target.jitterMixed = true;
            target.jitter = jitter;
            target.movedDraws += event.value;
        }
        target.lastFrame = core.frame;
        SetStateLocked(core, target, writing);
        HoldPickLocked(core, target);
        break;
    case EventKind::eClear:
    {
        float value = 0.0f;
        std::memcpy(&value, &event.value, sizeof(value));
        target.direction.Cleared(value);
        ++target.clears;
        Emptied(target);
        target.discarded = false;
        target.lastFrame = core.frame;
        SetStateLocked(core, target, writing);
        HoldPickLocked(core, target);
        break;
    }
    case EventKind::eWipe:
        ++target.clears;
        Emptied(target);
        target.discarded = false;
        target.lastFrame = core.frame;
        SetStateLocked(core, target, writing);
        HoldPickLocked(core, target);
        break;
    case EventKind::eDiscard:
    case EventKind::eGone:
        target.discarded = true;
        Emptied(target);
        break;
    case EventKind::eAccess:
        break;
    case EventKind::eBarrier:
        target.enhanced = target.layoutKnown = false;
        SetStateLocked(core, target, D3D12_RESOURCE_STATES(event.value));
        break;
    case EventKind::eSplit:
        UnknownLocked(core, target, Skip::eSplitBarrier);
        break;
    case EventKind::eEnhanced:
        target.enhanced = true;
        UnknownLocked(core, target, Skip::eEnhanced);
        if (event.value < list.layouts.size()) {
            target.layout = list.layouts[event.value];
            const auto& layout = target.layout;
            if (layout.discard || layout.before == D3D12_BARRIER_LAYOUT_UNDEFINED) {
                target.discarded = true;
                Emptied(target);
            }
            target.layoutKnown = layout.Complete() && order::DirectLayout(layout.after);
            if (Once(kOnceEnhanced)) LogLine(L"enhanced base subresource: layout=%u known=%d mip=%u slice=%u",
                unsigned(layout.after), int(target.layoutKnown), target.view.mip, target.view.slice);
        }
        break;
    case EventKind::eWindow:
    case EventKind::eJitter:
        break;   // MergeLocked's: it names no target
    }
}

// One executed list's notes, in the order it recorded them.
void RetireLocked(Core& core, ComPtr<ID3D12Resource>&& object);
void MergeLocked(Core& core, const ListState& list)
{
    ++core.stats.lists;
    if (list.outputTouched) {
        core.layerTarget = 0;
        if (list.direct && list.layerCopy && core.reader == core.submission.queue && list.overlay.Complete(list.overlay.target)
            && !core.stats.unseen && SafeAddRef(list.layerCopy)) {
            ComPtr<ID3D12Resource> image;
            image.Attach(list.layerCopy);
            if (core.layerCopy.Get() != image.Get()) {
                RetireLocked(core,std::move(core.layerCopy));
                core.layerCopy = std::move(image);
            }
            core.layerTicket = core.submission;
            core.layerTarget = list.overlay.target;
        }
    }
    core.graph.trace.Append(list.trace);
    core.stats.enhancedBarriers += list.enhancedBarriers;
    core.stats.unknownDepthDraws += list.unknownDepthDraws;
    core.stats.jitterMoves += list.jitterMoves;
    int32_t entries[kMaxListTargets];
    const size_t targets = std::min<size_t>(list.targets.size(), kMaxListTargets);
    for (size_t index = 0; index < targets; ++index) entries[index] = kUnresolved;
    uint64_t jitter = 0;   // what the list's viewports were moved by where the replay is: a list starts with none
    uint64_t window = 0;
    for (const Event& event : list.events)
    {
        if (event.kind == EventKind::eWindow) {
            window = event.subject;
            continue;
        }
        if (event.kind == EventKind::eJitter)
        {
            jitter = event.subject;
            continue;
        }
        if (event.kind == EventKind::eBarrier || event.kind == EventKind::eSplit || event.kind == EventKind::eEnhanced || event.kind == EventKind::eGone || event.kind == EventKind::eAccess)
        {
            if (!event.subject && event.kind == EventKind::eGone) {
                // Whatever shares the memory taken is gone. Nothing said whose it was: everything that may share it.
                const order::Placement place = event.value && event.value <= list.aliases.size() ? list.aliases[event.value - 1] : order::Placement{};
                ++core.stats.aliases;
                for (Tracked& current : core.tracked) if (!current.dead && !order::Apart(current.view.place, place)) {
                    if (current.view.key == core.depth.key) ++core.stats.aliasLosses;
                    if (current.access.queue == core.submission.queue) UseLocked(core, current);
                    current.discarded = true;
                    Emptied(current);
                    UnknownLocked(core, current, Skip::eStateNotSeen);
                }
                continue;
            }
            auto* resource = reinterpret_cast<const ID3D12Resource*>(uintptr_t(event.subject));
            // A first transition can precede the first bind. Resolve each exact
            // view from this list before distributing ranges to live siblings.
            if (event.kind == EventKind::eEnhanced) {
                for (size_t i = 0; i < targets; ++i)
                    if (entries[i] == kUnresolved && list.targets[i].resource == resource
                        && Affects(event, list.targets[i], list))
                        entries[i] = TrackLocked(core, list.targets[i]);
            }
            for (auto& current : core.tracked)
                if (!current.dead && current.view.resource == resource && Affects(event, current.view, list))
                    ApplyLocked(core, current, event, jitter, window, list);
            continue;
        }
        if (event.subject >= targets) continue;
        const size_t index = size_t(event.subject);
        if (entries[index] == kUnresolved) entries[index] = TrackLocked(core, list.targets[index]);
        if (entries[index] == kOtherDepth && event.kind == EventKind::eWrite) NoteOtherLocked(core, list.targets[index], event.value);
        if (entries[index] >= 0) ApplyLocked(core, core.tracked[size_t(entries[index])], event, jitter, window, list);
    }
}

// A list that was not seen recording may have moved anything anywhere.
void UnseenLocked(Core& core) noexcept
{
    core.layerTarget = 0;
    ++core.stats.unseen;
    core.graph.trace.Invalidate("unseen_list");
    for (Tracked& target : core.tracked)
        if (!target.dead) {
            if (target.access.queue == core.submission.queue) UseLocked(core, target);
            target.kept = {};
            UnknownLocked(core, target, Skip::eUnseenList);
        }
}

template<class T, size_t N> uint32_t Identity(std::array<ComPtr<T>, N>& ids, T* object, bool create) noexcept
{
    if (object) for (uint32_t i = 0; i < N; ++i) {
        if (ids[i].Get() == object) return i;
        if (create && !ids[i]) {
            ids[i] = object;
            return i;
        }
    }
    return order::kInvalid;
}

uint32_t KnownFences(const Core& core) noexcept
{
    uint32_t count = 0;
    for (const auto& item : core.timelines) count += item ? 1u : 0u;
    return count;
}

struct Submitted
{
    order::Ticket ticket;
    uint64_t epoch = 0;
};
void OnSubmit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, Submitted& submitted) noexcept
try
{
    if (!lists || !count) return;
    Core& core = *gCore;
    InsideScope inside;
    // Another device's queue (a generator's own, a video decoder's) is none of the observer's business.
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device || device.Get() != gDevice.load(std::memory_order_acquire)) return;
    const void* const feedList = gFeedList.load(std::memory_order_acquire);
    const uint64_t epoch = gEpoch.load(std::memory_order_acquire);
    bool game = false, unseen = false;
    {
        std::lock_guard lock(core.mutex);
        if (!core.attached || device.Get() != core.device.Get() || epoch != gEpoch.load(std::memory_order_acquire)) return;
        const uint32_t q = Identity(core.queues, queue, true);
        submitted.ticket = core.submission = core.ordering.Begin(q);
        submitted.epoch = epoch;
        const size_t traceBegin = core.graph.trace.Size();
        for (UINT index = 0; index < count; ++index)
        {
            ID3D12CommandList* const raw = lists[index];
            if (!raw) continue;
            if (raw == feedList)
            {
                core.captureOpen = false;   // from here on the game's lists run after the copies
                continue;
            }
            game = true;
            const ListState* const state = FindList(raw);
            if (state && state->epoch == epoch && state->phase == Phase::eClosed && !state->overflowed)
            {
                MergeLocked(core, *state);
                continue;
            }
            const D3D12_COMMAND_LIST_TYPE type = raw->GetType();
            if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) continue;
            UnseenLocked(core);
            unseen = true;
        }
        if (!core.ordering.Reliable(submitted.ticket)) {
            // Neither list's final state can be inferred from callback order.
            // A later signal proves completion but cannot recover that order.
            ++core.stats.overlaps;
            // V1.8.1: which went first matters to the trace only where the two touch the same pictures.
            for (const auto& other : core.traced)
                if (other.ticket.queue == q && core.ordering.Inside(q, other.ticket.value, other.ticket.value)
                    && core.graph.trace.Depends(other.begin, other.end, traceBegin, core.graph.trace.Size())) {
                    core.graph.trace.Invalidate("overlap");
                    break;
                }
            if (core.layerTicket.queue == q) core.layerTarget = 0;
        }
        std::erase_if(core.traced, [&](const Core::Traced& other) {
            return !core.ordering.Inside(other.ticket.queue, other.ticket.value, other.ticket.value);
        });
        if (core.graph.trace.Size() > traceBegin) core.traced.push_back({submitted.ticket, traceBegin, core.graph.trace.Size()});
        // The targets this submission used at the same time as another (UseLocked).
        bool crossed = false;
        for (auto& target : core.tracked) {
            if (!target.crossed) continue;
            target.crossed = false;
            if (target.dead) continue;
            crossed = true;
            target.kept = {};
            UnknownLocked(core, target, Skip::eQueueOrder);
        }
        if (crossed) ++core.stats.crossed;
    }
    if (unseen && Once(kOnceUnseen)) LogLine(L"a command list was submitted that was not seen recording: target states are unknown until seen again");
    // The frame's first submission of the game's, for the feed. What the presenting thread submits between Capture
    // and EndFrame is the feed's and the generator's own work.
    if (game && queue == gQueue.load(std::memory_order_acquire) && gPresentThread.load(std::memory_order_acquire) != GetCurrentThreadId()
        && gFirstPending.exchange(false, std::memory_order_acq_rel))
        live::FirstSubmit();
}
catch (...) {}

// ---- hooks ----
// From the Windows SDK's ID3D12GraphicsCommandList(Vtbl), ...4, ...6, ...7, ID3D12DeviceVtbl, ID3D12CommandQueueVtbl.
enum ListMethod : int
{
    kClose = 9, kReset = 10, kClearState = 11, kDrawInstanced = 12, kDrawIndexedInstanced = 13, kRSSetViewports = 21,
    kResourceBarrier = 26, kExecuteBundle = 27, kOMSetRenderTargets = 46, kClearDepthStencilView = 47, kClearRenderTargetView = 48, kDiscardResource = 51, kSetPredication = 55,
    kExecuteIndirect = 59, kBeginRenderPass = 68, kEndRenderPass = 69, kDispatchMesh = 79, kBarrier = 80,
    // The game's anti-aliasing pass (d3d12taa.1).
    kResolveSubresource = 19,
    kDispatch = 14, kCopyTextureRegion = 16, kCopyResource = 17, kSetPipelineState = 25, kSetDescriptorHeaps = 28,
    kSetComputeRootSignature = 29, kSetGraphicsRootSignature = 30, kSetComputeRootDescriptorTable = 31,
    kSetGraphicsRootDescriptorTable = 32, kSetComputeRoot32BitConstant = 33, kSetGraphicsRoot32BitConstant = 34,
    kSetComputeRoot32BitConstants = 35, kSetGraphicsRoot32BitConstants = 36, kSetComputeRootConstantBufferView = 37,
    kSetGraphicsRootConstantBufferView = 38, kSetComputeRootShaderResourceView = 39, kSetGraphicsRootShaderResourceView = 40,
    kSetComputeRootUnorderedAccessView = 41, kSetGraphicsRootUnorderedAccessView = 42,
};
enum OtherMethod : int
{
    kCreateCommandList = 12, kCreateRenderTargetView = 20, kCreateDepthStencilView = 21, kCopyDescriptors = 23,
    kCopyDescriptorsSimple = 24, kExecuteCommandLists = 10,
    kSignalQueue = 14, kWaitQueue = 15, kCpuFence = 10,
};
// The device methods the anti-aliasing pass needs (d3d12taa.1), in a table of trampolines of their own (Which 3): their
// indices meet the queue's.
enum DeviceMethod : int
{
    kCreateGraphicsPipelineState = 10, kCreateComputePipelineState = 11, kCreateRootSignature = 16, kCreateConstantBufferView = 17,
    kCreateShaderResourceView = 18, kCreateUnorderedAccessView = 19, kCreatePipelineState = 47,
    // mipbias.1: ID3D12Device's CreateSampler, and ID3D12Device11's CreateSampler2 (the 80th entry of its table:
    // ID3D12Device's 44 and each later interface's own, counted in the 10.0.28000.0 SDK's d3d12.h).
    kCreateSampler = 22, kCreateSampler2 = 79,
    // V1.8.1: where resources are placed. ID3D12Device's two, ID3D12Device8's CreatePlacedResource1 and ID3D12Device10's
    // CreatePlacedResource2 (counted the same way).
    kCreateCommittedResource = 27, kCreatePlacedResource = 29, kCreatePlacedResource1 = 70, kCreatePlacedResource2 = 77,
    // And the later ways to commit one: ID3D12Device4's, ID3D12Device8's and ID3D12Device10's.
    kCreateCommittedResource1 = 53, kCreateCommittedResource2 = 69, kCreateCommittedResource3 = 76,
    kLoadGraphics = 9, kLoadCompute = 10, kLoadStream = 13, // ID3D12PipelineLibrary and ID3D12PipelineLibrary1
};

// `Which` is the vtable: 0 the direct list, 1 the compute list when it has its own function bodies, 2 the device and
// queue methods, whose indices don't collide, 3 the extra device methods, 4 resources and 5 pipeline libraries.
template<int Which, int Index> void* gTrampoline = nullptr;
template<class Fn, int Which, int Index> Fn Original() noexcept { return reinterpret_cast<Fn>(gTrampoline<Which, Index>); }

using List = ID3D12GraphicsCommandList;
using List4 = ID3D12GraphicsCommandList4;
using List6 = ID3D12GraphicsCommandList6;
using List7 = ID3D12GraphicsCommandList7;
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(List*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(List*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using ClearStateFn = void(STDMETHODCALLTYPE*)(List*, ID3D12PipelineState*);
using ViewportsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_VIEWPORT*);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, INT, UINT);
using ResourceBarrierFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RESOURCE_BARRIER*);
using ExecuteBundleFn = void(STDMETHODCALLTYPE*)(List*, ID3D12GraphicsCommandList*);
using TargetsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
using DiscardResourceFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, const D3D12_DISCARD_REGION*);
using ExecuteIndirectFn = void(STDMETHODCALLTYPE*)(List*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using BeginRenderPassFn = void(STDMETHODCALLTYPE*)(List4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using EndRenderPassFn = void(STDMETHODCALLTYPE*)(List4*);
using DispatchMeshFn = void(STDMETHODCALLTYPE*)(List6*, UINT, UINT, UINT);
using EnhancedBarrierFn = void(STDMETHODCALLTYPE*)(List7*, UINT32, const D3D12_BARRIER_GROUP*);
using CreateCommandListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateDsvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescriptorsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDescriptorsSimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using ExecuteCommandListsFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
// The game's anti-aliasing pass (d3d12taa.1).
using DispatchFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT);
using CopyTextureRegionFn = void(STDMETHODCALLTYPE*)(List*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, ID3D12Resource*);
using SetPipelineFn = void(STDMETHODCALLTYPE*)(List*, ID3D12PipelineState*);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(List*, UINT, ID3D12DescriptorHeap* const*);
using SetRootSignatureFn = void(STDMETHODCALLTYPE*)(List*, ID3D12RootSignature*);
using SetRootTableFn = void(STDMETHODCALLTYPE*)(List*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using SetRootConstantFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT);
using SetRootConstantsFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, const void*, UINT);
using SetRootAddressFn = void(STDMETHODCALLTYPE*)(List*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using CreateGraphicsPipelineFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using CreateComputePipelineFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CreateRootSignatureFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateCbvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateCommitted1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void**);
using CreateCommitted2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1*,
    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void**);
using CreateCommitted3Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1*,
    D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32, const DXGI_FORMAT*, REFIID, void**);
using CreatePlacedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreatePlaced1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES,
    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreatePlaced2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
    const D3D12_CLEAR_VALUE*, UINT32, const DXGI_FORMAT*, REFIID, void**);
using CreateSrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateUavFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);

// ---- the sub-pixel jitter: the one thing a hook puts on a list of the game's ----
// These work from the list's own state and from atomics, like the notes. They run on Jittering(), not on Active():
// a list that holds moved viewports is followed until it has the game's own back, attached or not.

// The scene's viewport covers its whole target. One that does not (a cascade in an atlas, a picture in a corner, a
// part of the screen) stays where the game put it.
bool CoversTarget(const D3D12_VIEWPORT& viewport, uint32_t width, uint32_t height) noexcept
{
    return std::fabs(viewport.TopLeftX) <= 0.5f && std::fabs(viewport.TopLeftY) <= 0.5f
        && std::fabs(viewport.Width - float(width)) <= 1.0f && std::fabs(viewport.Height - float(height)) <= 1.0f;
}

// What the list's viewports should be moved by now, with the moved copies in `moved`. 0: the game's own belong on
// it, which is the answer whenever something is not established: no offset, no depth pick, viewports or a depth view
// that were not followed since they were set, a list that was not seen being reset. It is also the answer for the
// feed's own list and for whatever the presenting thread records between Capture and EndFrame: that is the feed's and
// the generator's work, as it is for ExecuteCommandLists, and the game is inside its Present call then.
uint64_t MovedViewports(const ListState& state, const void* list, D3D12_VIEWPORT* moved) noexcept
{
    // The offset first and the gate's session after it: SetJitter raises the gate before it stores an offset, so the
    // session read here is never older than the offset.
    const uint64_t jitter = gJitter.load(std::memory_order_acquire);
    const uint32_t session = JitterSession();
    if (!jitter || !state.viewportCount || state.viewSession != session || !state.boundDepth || state.boundSession != session) return 0;
    if (state.boundDepth != gSceneDepth.load(std::memory_order_acquire) || state.epoch != gEpoch.load(std::memory_order_acquire)
        || list == gFeedList.load(std::memory_order_acquire) || gPresentThread.load(std::memory_order_acquire) == GetCurrentThreadId())
        return 0;
    float x = 0.0f, y = 0.0f;
    UnpackJitter(jitter, x, y);
    bool any = false;
    for (uint32_t index = 0; index < state.viewportCount; ++index)
    {
        moved[index] = state.viewports[index];
        if (!CoversTarget(moved[index], state.boundWidth, state.boundHeight)) continue;
        moved[index].TopLeftX += x;
        moved[index].TopLeftY += y;
        any = true;
    }
    return any ? jitter : 0;
}

// The game's own viewports go back onto the list. What a list holds moved it has been followed with ever since, so
// the viewports kept for it are the game's last.
void RestoreViewports(ListState& state, List* list, ViewportsFn original) noexcept
{
    if (!state.jitter) return;
    if (original && state.viewportCount) original(list, state.viewportCount, state.viewports);
    NoteJitter(state, 0);
}

// The game sets its viewports. True: moved copies went onto the list in their place and the call is not forwarded.
bool OnJitterViewports(List* list, UINT count, const D3D12_VIEWPORT* viewports, ViewportsFn original) noexcept
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return false;
    if (!viewports || !count || count > kMaxViewports)
    {
        // A call the runtime may refuse, which would leave on the list what is there now: the game's own go back
        // first, and after the call nothing is known.
        RestoreViewports(*state, list, original);
        state->viewportCount = 0;
        return false;
    }
    std::memcpy(state->viewports, viewports, size_t(count) * sizeof(D3D12_VIEWPORT));
    state->viewportCount = count;
    state->viewSession = JitterSession();
    D3D12_VIEWPORT moved[kMaxViewports];
    const uint64_t jitter = MovedViewports(*state, list, moved);
    NoteJitter(*state, jitter);
    if (!jitter) return false;   // the game's own: its call goes through as it is
    original(list, count, moved);
    ++state->jitterMoves;
    return true;
}

// The list's targets changed (`depth`: the depth view bound now, 0 for none). With the scene's depth bound, the
// viewports the game set before go on moved, by the offset as it is now; with anything else bound, the game's own go
// back before it can draw.
void OnJitterBind(List* list, SIZE_T depth, ViewportsFn original) noexcept
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    ViewEntry view;
    const bool known = depth && Lookup(*state, depth, view) && view.kind == Kind::eDepth;
    state->boundDepth = known ? view.key : 0;
    state->boundWidth = known ? view.Width() : 0;
    state->boundHeight = known ? view.Height() : 0;
    state->boundSession = JitterSession();
    D3D12_VIEWPORT moved[kMaxViewports];
    const uint64_t jitter = MovedViewports(*state, list, moved);
    if (jitter == state->jitter) return;
    if (!jitter)
    {
        RestoreViewports(*state, list, original);
        return;
    }
    if (!original) return;
    original(list, state->viewportCount, moved);
    ++state->jitterMoves;
    NoteJitter(*state, jitter);
}

// ClearState takes the list's viewports and its targets with everything else: nothing to put back, nothing to keep.
void OnJitterClearState(const void* list) noexcept
{
    ListState* const state = FindList(list);
    if (!state || state->phase != Phase::eOpen) return;
    NoteJitter(*state, 0);
    state->viewportCount = 0;
    state->boundDepth = 0;
}

// A Close or a Reset the notes did not see, because no chain is attached any more. After either the list holds no
// viewports of the jitter's.
void OnJitterGone(const void* list) noexcept
{
    if (ListState* const state = FindList(list)) ForgetJitter(*state);
}

// ---- the game's anti-aliasing pass (d3d12taa.1): judged where it is recorded ----
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept;

std::atomic<uint64_t> gPassesJudged{0}, gPassesTouching{0}, gPassesUnknownRoot{0};

// The feed watches the game's passes: the calls they are recorded in judge them.
inline bool Watching() noexcept
{
    return gEffects.load(std::memory_order_acquire) != 0 && tInside == 0;
}

// What a pass about to be recorded reads and writes, each texture once, and where its constants come from.
struct Pass
{
    shader_threads::Group threads{};
    uint32_t displayedSlot = graph::kWrites;
    bool compute = false;
    bool reflected = false;              // its shader's registers were read; else every range of its root signature
    bool made = false;                   // its pipeline was seen made
    bool plain = true;                   // every output a 2D texture the table knows
    uint32_t unknownReads = 0, unknownWrites = 0;
    live_policy::EffectRead reads[kPassReads];
    ID3D12Resource* readResources[kPassReads]{};
    DXGI_FORMAT readViews[kPassReads]{};
    bool readWhole[kPassReads]{};
    uint64_t readWindow[kPassReads]{};
    bool readSimultaneous[kPassReads]{};
    uint32_t readCount = 0;
    live_policy::EffectWrite writes[kPassWrites];
    ID3D12Resource* writeResources[kPassWrites]{};
    DXGI_FORMAT writeViews[kPassWrites]{};
    bool writeWhole[kPassWrites]{};
    bool writeSimultaneous[kPassWrites]{};
    uint32_t writeCount = 0;
    ConstantSource sources[kDumpSlots];
    uint32_t sourceCount = 0;
};

// The pass's own call, made by the observer where the pass has to run with something of its in its place.
struct Recorder
{
    void (*record)(const Recorder&) noexcept = nullptr;
    void* original = nullptr;
    List* list = nullptr;
    UINT a = 0, b = 0, c = 0, d = 0;
    INT base = 0;                        // an indexed draw's
    void operator()() const noexcept
    {
        if (record) record(*this);
    }
};

void RecordDispatch(const Recorder& recorder) noexcept
{
    reinterpret_cast<DispatchFn>(recorder.original)(recorder.list, recorder.a, recorder.b, recorder.c);
}

void RecordDraw(const Recorder& recorder) noexcept
{
    reinterpret_cast<DrawInstancedFn>(recorder.original)(recorder.list, recorder.a, recorder.b, recorder.c, recorder.d);
}

void RecordIndexedDraw(const Recorder& recorder) noexcept
{
    reinterpret_cast<DrawIndexedInstancedFn>(recorder.original)(recorder.list, recorder.a, recorder.b, recorder.c, recorder.base, recorder.d);
}

void AddRead(Pass& pass, const BindingView& view, uint64_t now) noexcept
{
    if (view.kind != Binding::eRead || !view.resource) return;
    const auto id = GraphId(view.resource,view.sub);
    for (uint32_t index = 0; index < pass.readCount; ++index)
        if (pass.reads[index].id == id) return;
    uint64_t frame = 0, order = 0, window = 0;
    const bool written = WrittenAt(id, frame, order, window);
    if (view.copyOnly && (!written || (frame != now && frame + 1 != now))) return;
    if (pass.readCount >= kPassReads) { pass.plain = false; return; }
    const uint32_t at = pass.readCount++;
    live_policy::EffectRead& read = pass.reads[at];
    read = live_policy::EffectRead{};
    read.id = id;
    read.width = view.width;
    read.height = view.height;
    read.format = view.format;
    pass.readWindow[at] = window;
    if (written)
    {
        read.drawn = frame == now;
        read.drawnBefore = frame + 1 == now;
        read.order = read.drawn ? uint32_t(order & 0x7FFFFFFFu) + 1u : 0u;
    }
    pass.readResources[at] = view.resource;
    pass.readViews[at] = view.viewFormat;
    pass.readWhole[at] = view.whole && !view.copyOnly;
    pass.readSimultaneous[at] = view.simultaneous;
}

void AddWrite(Pass& pass, const BindingView& view) noexcept
{
    if (view.kind == Binding::eWriteOther)
    {
        pass.plain = false;
        return;
    }
    if ((view.kind != Binding::eWrite && view.kind != Binding::eColour) || !view.resource) return;
    for (uint32_t index = 0; index < pass.writeCount; ++index)
        if (pass.writes[index].id == GraphId(view.resource,view.sub)) return;
    if (pass.writeCount >= kPassWrites)
    {
        pass.plain = false;
        return;
    }
    const uint32_t at = pass.writeCount++;
    live_policy::EffectWrite& write = pass.writes[at];
    write = live_policy::EffectWrite{};
    write.id = GraphId(view.resource,view.sub);
    write.width = view.width;
    write.height = view.height;
    write.format = view.format;
    pass.writeResources[at] = view.resource;
    pass.writeViews[at] = view.viewFormat;
    pass.writeWhole[at] = view.whole;
    pass.writeSimultaneous[at] = view.simultaneous;
}

// The descriptor `offset` places into the table the list set at `table`, in its shader-visible heap.
bool TableView(const ListState& state, uint64_t table, uint32_t offset, BindingView& view) noexcept
{
    const UINT increment = gViewIncrement.load(std::memory_order_relaxed);
    if (!increment || !state.viewGpu || !table || table < state.viewGpu) return false;
    const uint64_t at = table - state.viewGpu + uint64_t(offset) * increment;
    if (at >= state.viewBytes) return false;
    return LookupBinding(SIZE_T(state.viewCpu + at), increment, view);
}

// One register of `kind` the pass reads through `place`. `declared`: the shader says it uses it, so one that cannot be
// followed counts as unknown (an output not known makes the pass no effect of the game's); false for a register of a
// range the fallback reads whole, whose holes say nothing.
void ReadPlace(const ListState& state, const RootState& root, d3d12_bindings::Register kind, const d3d12_bindings::Place& place,
    Pass& pass, bool declared, uint64_t now) noexcept
{
    const auto missing = [&]() {
        if (!declared) return;
        if (kind == d3d12_bindings::Register::eRead) ++pass.unknownReads;
        else if (kind == d3d12_bindings::Register::eWrite)
        {
            ++pass.unknownWrites;
            pass.plain = false;
        }
    };
    if (place.parameter < 0 || !root.layout || uint32_t(place.parameter) >= kMaxRootParameters
        || size_t(place.parameter) >= root.layout->parameters.size())
    {
        missing();
        return;
    }
    const uint32_t index = uint32_t(place.parameter);
    if (!((root.set >> index) & 1))
    {
        missing();
        return;
    }
    const d3d12_bindings::RootParameter& parameter = root.layout->parameters[index];
    if (place.table)
    {
        BindingView view;
        if (!TableView(state, root.values[index], place.offset, view))
        {
            missing();
            return;
        }
        if (view.kind == Binding::eNull) return;
        if (kind == d3d12_bindings::Register::eRead) AddRead(pass, view, now);
        else if (kind == d3d12_bindings::Register::eWrite) AddWrite(pass, view);
        else if (kind == d3d12_bindings::Register::eConstants && view.kind == Binding::eConstants && pass.sourceCount < kDumpSlots)
        {
            ConstantSource& source = pass.sources[pass.sourceCount++];
            source = ConstantSource{};
            source.kind = 2;
            source.parameter = index;
            source.offset = place.offset;
            source.address = view.address;
            source.bytes = live_policy::ConstantWindow(view.address, view.bytes, kDumpBytes);
        }
        return;
    }
    switch (parameter.type)
    {
    case d3d12_bindings::Parameter::eConstants:
        if (pass.sourceCount < kDumpSlots && parameter.values && parameter.valueOffset < kMaxRootValues)
        {
            ConstantSource& source = pass.sources[pass.sourceCount++];
            source = ConstantSource{};
            source.kind = 1;
            source.parameter = index;
            source.count = (std::min)(parameter.values, kMaxRootValues - parameter.valueOffset);
            std::memcpy(source.values, root.constants + parameter.valueOffset, sizeof(uint32_t) * source.count);
        }
        break;
    case d3d12_bindings::Parameter::eConstantBuffer:
        if (pass.sourceCount < kDumpSlots && root.values[index])
        {
            ConstantSource& source = pass.sources[pass.sourceCount++];
            source = ConstantSource{};
            source.kind = 2;
            source.parameter = index;
            source.address = root.values[index];
            source.bytes = live_policy::ConstantWindow(source.address, 0, kDumpBytes);
            source.open = true;
        }
        break;
    case d3d12_bindings::Parameter::eWrite:
        pass.plain = false;   // a buffer it writes through a root descriptor
        break;
    default:
        break;
    }
}

// What the pass about to be recorded on the list reads and writes through its root signature. False: the signature
// is not known (made before the hooks, or not readable), or the list's pipeline is not.
bool GatherPass(const ListState& state, bool compute, Pass& pass, uint64_t now) noexcept
{
    const RootState& root = compute ? state.compute : state.graphics;
    if (!root.layout || !state.pipelineKnown) return false;
    pass.compute = compute;
    const bool pixel = !compute;
    const PipelineInfo* const info = FindPipeline(state.pipeline);
    pass.made = info != nullptr;
    if (compute && info && info->compute) pass.threads = info->threads;
    if (info && info->compute == compute && info->reflected)
    {
        pass.reflected = true;
        for (const d3d12_bindings::ShaderRegisters& range : info->registers)
        {
            const bool bounded = range.upper != UINT32_MAX;
            const uint64_t last = (std::min)(uint64_t(range.upper), uint64_t(range.lower) + kRangeCap - 1);
            for (uint64_t reg = range.lower; reg <= last; ++reg)
                ReadPlace(state, root, range.kind, d3d12_bindings::Locate(*root.layout, range.kind, range.space, uint32_t(reg), pixel), pass,
                    bounded, now);
        }
        return true;
    }
    const d3d12_bindings::RootLayout& layout = *root.layout;
    for (size_t index = 0; index < layout.parameters.size() && index < kMaxRootParameters; ++index)
    {
        const d3d12_bindings::RootParameter& parameter = layout.parameters[index];
        if (!d3d12_bindings::Visible(parameter.visibility, pixel)) continue;
        if (parameter.type != d3d12_bindings::Parameter::eTable)
        {
            const d3d12_bindings::Register kind = parameter.type == d3d12_bindings::Parameter::eRead ? d3d12_bindings::Register::eRead
                : parameter.type == d3d12_bindings::Parameter::eWrite ? d3d12_bindings::Register::eWrite : d3d12_bindings::Register::eConstants;
            d3d12_bindings::Place place;
            place.parameter = int(index);
            ReadPlace(state, root, kind, place, pass, false, now);
            continue;
        }
        for (uint32_t at = 0; at < parameter.rangeCount; ++at)
        {
            const size_t which = size_t(parameter.firstRange) + at;
            if (which >= layout.ranges.size()) break;
            const d3d12_bindings::RootRange& range = layout.ranges[which];
            const uint32_t count = (std::min)(range.count, kRangeCap);
            for (uint32_t step = 0; step < count; ++step)
            {
                d3d12_bindings::Place place;
                place.parameter = int(index);
                place.offset = range.offset + step;
                place.table = true;
                ReadPlace(state, root, range.kind, place, pass, false, now);
            }
        }
    }
    return true;
}

// This frame's camera offset, as stored: the one a whole number of periods earlier (the nearest the history holds).
bool PredictLocked(const TaaState& taa, uint64_t frame, float& x, float& y, uint32_t& period) noexcept
{
    const live_policy::GameJitterFind& known = taa.jitter;
    period = known.found ? known.period : 0;
    if (!known.found || !known.period || !taa.history) return false;
    const ConstantsEntry* before = nullptr;
    for (uint64_t back = known.period; back < kConstantsHistory && back < frame && !before; back += known.period)
    {
        const ConstantsEntry& entry = taa.history[(frame - back) % kConstantsHistory];
        if (entry.frame == frame - back) before = &entry;
    }
    if (!before || known.index + 1 >= kConstantFloats) return false;
    const float storedX = before->values[known.index], storedY = before->values[known.index + 1];
    if (!std::isfinite(storedX) || !std::isfinite(storedY)) return false;
    x = storedX * known.scaleX;
    y = storedY * known.scaleY;
    return std::fabs(x) < 1.0f && std::fabs(y) < 1.0f;
}

// The first passes of each scene size that read the vectors, each on a line, as the DirectX 11 observer traces its
// own: what it reads (width x height / format / v = the vectors, d = drawn this frame, b = by the previous one) and
// writes, and what the judge made of it. An engine whose anti-aliasing is never found shows here which rule its pass
// misses.
// `edge`: what the trace back from the screen takes it for (unrealup.3).
void TracePass(const Pass& pass, const void* pipeline, const live_policy::EffectVerdict& verdict, const PickShape& velocity, uint64_t now,
    const graph::Step& edge) noexcept
{
    uint32_t trace = 0;
    {
        std::lock_guard taaLock(gTaaMutex);
        TaaState& taa = *gTaa;
        if (velocity.width != taa.traceWidth || velocity.height != taa.traceHeight)
        {
            taa.traceWidth = velocity.width;
            taa.traceHeight = velocity.height;
            taa.traces = taa.tracedCount = 0;
        }
        if (taa.traces >= kMaxTraces) return;
        uint32_t at = 0;
        while (at < taa.tracedCount && taa.traced[at].pipeline != pipeline) ++at;
        if (at == std::size(taa.traced)) return;
        if (at == taa.tracedCount) taa.traced[taa.tracedCount++] = {pipeline, 0};
        if (taa.traced[at].count >= 2) return;
        ++taa.traced[at].count;
        trace = ++taa.traces;
    }
    char line[480]{};
    size_t used = 0;
    const auto add = [&](const char* format, auto... values) {
        if (used + 1 >= sizeof(line)) return;
        const int wrote = std::snprintf(line + used, sizeof(line) - used, format, values...);
        if (wrote > 0) used = (std::min)(sizeof(line) - 1, used + size_t(wrote));
    };
    add("reads");
    for (uint32_t index = 0; index < pass.readCount; ++index)
    {
        const live_policy::EffectRead& read = pass.reads[index];
        add(" %ux%u/%u/%s%s%s", read.width, read.height, unsigned(read.format), read.vectors ? "v" : "", read.drawn ? "d" : "",
            read.drawnBefore ? "b" : "");
    }
    add(" | writes");
    for (uint32_t index = 0; index < pass.writeCount; ++index)
        add(" %ux%u/%u%s", pass.writes[index].width, pass.writes[index].height, unsigned(pass.writes[index].format),
            pass.writeWhole[index] ? "" : "/part");
    LogLine(L"game %ls trace %u frame=%llu scene=%ux%u: %hs | judged %hs pictures=%u histories=%u plain=%d shader_read=%d/%d "
        L"unknown_reads=%u unknown_writes=%u constants=%u traced as %hs", pass.compute ? L"compute" : L"full-screen", trace,
        static_cast<unsigned long long>(now), velocity.width, velocity.height, line, live_policy::GameEffectName(verdict.effect),
        verdict.pictures, verdict.histories, int(pass.plain), int(pass.reflected), int(pass.made), pass.unknownReads, pass.unknownWrites, pass.sourceCount,
        !edge.temporal ? "no_history" : edge.other ? "another_effect" : "anti_aliasing");
}

// An upscaler built into the engine (FSR 2 as shaders, with no DLL to hook) is a chain of passes: one reads the scene's
// depth and vectors, the later ones only what that made of them, and the last ones write at the size of the screen. No
// single pass has everything DLSS needs, so the judge above finds nothing. A pass that takes a smaller picture and an
// image of its output's own size into that output names the two sizes; then every pass of the next two whole frames that
// touches either size is written down, each texture by a number of its own, so the chain can be read off the log.
struct UpscalerTrace
{
    static constexpr uint32_t kSizes = 6, kLines = 70;
    static constexpr uint64_t kAgain = 1800;        // frames before the same sizes are written down again: a menu came first
    struct Pair { uint32_t width = 0, height = 0, outWidth = 0, outHeight = 0; uint64_t at = 0; } pairs[kSizes];
    uint32_t pairCount = 0, lines = 0, textures = 0;
    uint64_t from = 0;                              // the first of the two frames written down (0: none)
    uintptr_t ids[192]{};
};
std::mutex gUpscalerMutex;
UpscalerTrace gUpscaler;
std::atomic<uint64_t> gUpscalerFrom{0};
std::atomic<bool> gUpscalerFull{false};             // every pair of sizes is taken: only the frames in hand are left

void TraceUpscaler(const Pass& pass, const void* pipeline, const void* list, const PickShape& depth, const PickShape& velocity,
    uint32_t groupsX, uint32_t groupsY, uint64_t now)
{
    const uint64_t from = gUpscalerFrom.load(std::memory_order_acquire);
    const bool writing = from && now >= from && now < from + 2;
    if (!writing)
    {
        if (from && now < from) return;
        if (gUpscalerFull.load(std::memory_order_relaxed) || !pass.compute || pass.readCount < 4) return;
        for (uint32_t index = 0; index < pass.writeCount; ++index)
        {
            const live_policy::EffectWrite& write = pass.writes[index];
            if (write.width < 1280 || write.height < 720) continue;
            bool same = false;
            const live_policy::EffectRead* lesser = nullptr;
            for (uint32_t at = 0; at < pass.readCount; ++at)
            {
                const live_policy::EffectRead& read = pass.reads[at];
                if (read.width == write.width && read.height == write.height) same = true;
                if (!read.width || !read.height) continue;
                const float x = float(write.width) / float(read.width), y = float(write.height) / float(read.height);
                if (x >= 1.1f && x <= 3.2f && std::fabs(x - y) < 0.03f * x && (!lesser || read.width > lesser->width)) lesser = &read;
            }
            if (!same || !lesser) continue;
            std::lock_guard lock(gUpscalerMutex);
            UpscalerTrace& trace = gUpscaler;
            if (gUpscalerFrom.load(std::memory_order_relaxed) != from) return;
            for (uint32_t pair = 0; pair < trace.pairCount; ++pair)
                if (trace.pairs[pair].width == lesser->width && trace.pairs[pair].height == lesser->height
                    && trace.pairs[pair].outWidth == write.width && trace.pairs[pair].outHeight == write.height
                    && now < trace.pairs[pair].at + UpscalerTrace::kAgain) return;
            if (trace.pairCount == UpscalerTrace::kSizes) return;
            trace.pairs[trace.pairCount++] = {lesser->width, lesser->height, write.width, write.height, now};
            if (trace.pairCount == UpscalerTrace::kSizes) gUpscalerFull.store(true, std::memory_order_relaxed);
            trace.lines = trace.textures = 0;
            trace.from = now + 1;
            gUpscalerFrom.store(now + 1, std::memory_order_release);
            LogLine(L"game upscaler? a pass takes %ux%u to %ux%u: the passes of frames %llu and %llu follow (scene depth pick %ux%u, "
                L"vectors pick %ux%u)", lesser->width, lesser->height, write.width, write.height, static_cast<unsigned long long>(now + 1),
                static_cast<unsigned long long>(now + 2), depth.width, depth.height, velocity.width, velocity.height);
            return;
        }
        return;
    }
    std::lock_guard lock(gUpscalerMutex);
    UpscalerTrace& trace = gUpscaler;
    if (!trace.pairCount || trace.lines >= UpscalerTrace::kLines) return;
    const UpscalerTrace::Pair& pair = trace.pairs[trace.pairCount - 1];
    const auto touches = [&](uint32_t width, uint32_t height) {
        return (width == pair.width && height == pair.height) || (width == pair.outWidth && height == pair.outHeight);
    };
    bool any = false;
    for (uint32_t index = 0; index < pass.readCount; ++index) any = any || touches(pass.reads[index].width, pass.reads[index].height);
    for (uint32_t index = 0; index < pass.writeCount; ++index) any = any || touches(pass.writes[index].width, pass.writes[index].height);
    if (!any) return;
    const auto number = [&](uintptr_t id) {
        uint32_t at = 0;
        while (at < trace.textures && trace.ids[at] != id) ++at;
        if (at == trace.textures && at < std::size(trace.ids)) trace.ids[trace.textures++] = id;
        return at;
    };
    char line[900]{};
    size_t used = 0;
    const auto add = [&](const char* format, auto... values) {
        if (used + 1 >= sizeof(line)) return;
        const int wrote = std::snprintf(line + used, sizeof(line) - used, format, values...);
        if (wrote > 0) used = (std::min)(sizeof(line) - 1, used + size_t(wrote));
    };
    add("reads");
    for (uint32_t index = 0; index < pass.readCount; ++index)
    {
        const live_policy::EffectRead& read = pass.reads[index];
        add(" t%u=%ux%u/%u:%u%s%s%s%s", number(read.id), read.width, read.height, unsigned(read.format), unsigned(pass.readViews[index]),
            pass.readResources[index] == depth.resource && depth.resource ? "Z" : "",
            pass.readResources[index] == velocity.resource && velocity.resource ? "V" : "", read.drawn ? "d" : "", read.drawnBefore ? "b" : "");
    }
    add(" | writes");
    for (uint32_t index = 0; index < pass.writeCount; ++index)
        add(" t%u=%ux%u/%u:%u%s", number(pass.writes[index].id), pass.writes[index].width, pass.writes[index].height,
            unsigned(pass.writes[index].format), unsigned(pass.writeViews[index]), pass.writeSimultaneous[index] ? "s" : "");
    const PipelineInfo* const info = FindPipeline(pipeline);
    LogLine(L"game upscaler %u frame=%llu list=%04X %ls %04X groups=%ux%u of %ux%u: %hs | shader_read=%d unknown=%u/%u constants=%u%hs%hs", ++trace.lines,
        static_cast<unsigned long long>(now), unsigned(reinterpret_cast<uintptr_t>(list) >> 4) & 0xFFFFu, pass.compute ? L"compute" : L"draw",
        unsigned(reinterpret_cast<uintptr_t>(pipeline) >> 4) & 0xFFFFu, groupsX, groupsY, pass.threads.x, pass.threads.y, line,
        int(pass.reflected), pass.unknownReads, pass.unknownWrites, pass.sourceCount, info && !info->names.empty() ? " names: " : "",
        info ? info->names.c_str() : "");
}

// V1.8.1: why a pass judged the anti-aliasing is not one DLSS may take, each time that changes.
void NoteUnproven(const char* why, const Pass& pass, const live_policy::EffectVerdict& verdict, int depthRead, int motionRead,
    uint32_t groupsX, uint32_t groupsY) noexcept
{
    // The viewport the depth, the vectors and the picture were drawn through, packed as WindowVotes packs it (0: not known).
    const auto window = [&](int read) { return read >= 0 ? static_cast<unsigned long long>(pass.readWindow[read]) : 0ull; };
    {
        std::lock_guard taaLock(gTaaMutex);
        TaaState& taa = *gTaa;
        const bool said = why == taa.unproven;
        taa.unproven = why;
        if (!why || said || taa.unprovenLogs >= 24) return;
        ++taa.unprovenLogs;
    }
    LogLine(L"game temporal_aa: kept, %hs (%ls, pictures=%u histories=%u depth=%d vectors=%d writes=%u unknown_writes=%u "
        L"groups=%ux%u of %ux%u, output %ux%u, picture %ux%u, drawn through %llX / %llX / %llX)", why, pass.compute ? L"compute" : L"full-screen",
        verdict.pictures, verdict.histories, depthRead, motionRead, pass.writeCount, pass.unknownWrites, groupsX, groupsY, pass.threads.x,
        pass.threads.y, pass.writes[0].width, pass.writes[0].height, verdict.picture >= 0 ? pass.reads[verdict.picture].width : 0u,
        verdict.picture >= 0 ? pass.reads[verdict.picture].height : 0u, window(depthRead), window(motionRead), window(verdict.picture));
}

// Why the TAA event cannot be offered this pass ("" : it can).
const char* EventRefusal(const ListState& state, const Pass& pass, const live_policy::TaaOutputs& outputs, int depthRead) noexcept
{
    if (!pass.compute) return "a full-screen draw";
    if (!state.direct) return "a compute-queue list";
    if (outputs.dlss < 0) return "no output DLSS's image can go into";
    if (depthRead < 0) return "the pass does not read the scene's depth";
    if (pass.writeSimultaneous[outputs.dlss]) return "its output allows simultaneous access";
    if (!gTaaHooked.load(std::memory_order_acquire)) return "the hooks that put the list's bindings back are not placed";
    if (!state.pipelineKnown || !state.pipeline || !state.heapCount || state.bundled) return "the list's pipeline or heaps are not known";
    if (!state.compute.signature || !state.compute.layout || (state.graphics.signature && !state.graphics.layout))
        return "a root signature on the list is not known";
    return "";
}

// One kind of work's root signature and arguments back onto the list, as the game set them.
void RestoreRoot(List* list, const RootState& root, bool compute) noexcept
{
    if (!root.signature) return;
    ID3D12RootSignature* const signature = static_cast<ID3D12RootSignature*>(const_cast<void*>(root.signature));
    if (compute) list->SetComputeRootSignature(signature);
    else list->SetGraphicsRootSignature(signature);
    if (!root.layout) return;
    const std::vector<d3d12_bindings::RootParameter>& parameters = root.layout->parameters;
    for (UINT index = 0; index < UINT(parameters.size()) && index < kMaxRootParameters; ++index)
    {
        if (!((root.set >> index) & 1)) continue;
        const d3d12_bindings::RootParameter& parameter = parameters[index];
        const uint64_t value = root.values[index];
        switch (parameter.type)
        {
        case d3d12_bindings::Parameter::eTable:
        {
            D3D12_GPU_DESCRIPTOR_HANDLE handle{};
            handle.ptr = value;
            if (compute) list->SetComputeRootDescriptorTable(index, handle);
            else list->SetGraphicsRootDescriptorTable(index, handle);
            break;
        }
        case d3d12_bindings::Parameter::eConstants:
            if (parameter.values && parameter.valueOffset + parameter.values <= kMaxRootValues)
            {
                if (compute) list->SetComputeRoot32BitConstants(index, parameter.values, root.constants + parameter.valueOffset, 0);
                else list->SetGraphicsRoot32BitConstants(index, parameter.values, root.constants + parameter.valueOffset, 0);
            }
            break;
        case d3d12_bindings::Parameter::eConstantBuffer:
            if (compute) list->SetComputeRootConstantBufferView(index, value);
            else list->SetGraphicsRootConstantBufferView(index, value);
            break;
        case d3d12_bindings::Parameter::eRead:
            if (compute) list->SetComputeRootShaderResourceView(index, value);
            else list->SetGraphicsRootShaderResourceView(index, value);
            break;
        case d3d12_bindings::Parameter::eWrite:
            if (compute) list->SetComputeRootUnorderedAccessView(index, value);
            else list->SetGraphicsRootUnorderedAccessView(index, value);
            break;
        }
    }
}

// After the TAA event: the descriptor heaps, both root signatures with their arguments, and the pipeline as the game
// had them, before anything else of the game's is recorded. Under InsideScope (the list's notes stay the game's).
void RestoreBindings(List* list, const ListState& state) noexcept
{
    if (state.heapCount) list->SetDescriptorHeaps(state.heapCount, state.heaps);
    RestoreRoot(list, state.compute, true);
    RestoreRoot(list, state.graphics, false);
    if (state.pipeline) list->SetPipelineState(state.pipeline);
}

// The pass left out: the picture it reads over every output of its that takes it, between barriers from and back to
// the states the list's own barriers left them in (outputs: the state the pass needs them in). Outputs nothing goes
// over are written by the pass first (`run`). "" when done, else why not.
template<class Run> const char* CopyPicture(List* list, const ListState& state, const Pass& pass, int picture,
    const live_policy::TaaOutputs& outputs, Run& run) noexcept
{
    if (!outputs.takes) return "no output takes its picture";
    if (!pass.readWhole[picture]) return "its picture is part of a texture";
    ID3D12Resource* const source = pass.readResources[picture];
    if (pass.readSimultaneous[picture]) return "its picture allows simultaneous access";
    for (uint32_t index = 0; index < pass.writeCount; ++index)
        if ((outputs.takes & (1u << index)) && pass.writeSimultaneous[index]) return "an output allows simultaneous access";
    const auto found = state.states.find(source);
    if (found == state.states.end()) return "the state of its picture is not known on its list";
    const D3D12_RESOURCE_STATES from = D3D12_RESOURCE_STATES(found->second);
    const D3D12_RESOURCE_STATES written = pass.compute ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (outputs.others) run();
    InsideScope inside;
    D3D12_RESOURCE_BARRIER barriers[1 + kPassWrites];
    UINT count = 0;
    const bool move = (UINT(from) & UINT(D3D12_RESOURCE_STATE_COPY_SOURCE)) == 0;
    if (move) barriers[count++] = Transition(source, 0, from, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (uint32_t index = 0; index < pass.writeCount; ++index)
        if (outputs.takes & (1u << index)) barriers[count++] = Transition(pass.writeResources[index], 0, written, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(count, barriers);
    for (uint32_t index = 0; index < pass.writeCount; ++index)
    {
        if (!(outputs.takes & (1u << index))) continue;
        D3D12_TEXTURE_COPY_LOCATION destination{}, origin{};
        destination.pResource = pass.writeResources[index];
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;
        origin.pResource = source;
        origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        origin.SubresourceIndex = 0;
        list->CopyTextureRegion(&destination, 0, 0, 0, &origin, nullptr);
    }
    for (UINT index = 0; index < count; ++index)
        std::swap(barriers[index].Transition.StateBefore, barriers[index].Transition.StateAfter);
    list->ResourceBarrier(count, barriers);
    return "";
}

// What the game wrote into one of a pass's constant buffers, as floats. One bound without a size is read past the memory
// page it starts in, as far as the buffer the game mapped goes: Unreal Engine's view buffer starts anywhere in a page.
uint32_t ReadSource(const ConstantSource& source, float (&values)[1024]) noexcept
{
    if (source.kind != 2 || !source.address) return 0;
    const uint32_t most = source.open || !source.bytes ? uint32_t(sizeof(values)) : (std::min)(source.bytes, uint32_t(sizeof(values)));
    return ReadMapped(source.address, most, values) / 4;
}

// V1.8.1: the part of its targets the view is drawn in, from Unreal Engine's view buffer.
bool UnrealRegionNow(const Pass& pass, uint32_t width, uint32_t height, live_policy::SceneRegion& region) noexcept
{
    float values[1024];
    for (uint32_t index = 0; index < pass.sourceCount; ++index)
        if (live_policy::UnrealViewRegion(values, ReadSource(pass.sources[index], values), width, height, region)) return true;
    return false;
}

// V1.8.1: Unreal Engine's view buffer among the constant buffers the anti-aliasing pass has bound, read where the game
// wrote it (live_policy::ReadUnrealView, as the DirectX 11 observer reads its copy at the same pass): this very frame's
// camera offset in pixels of the scene, as the game stores it. The offset alone: in Unreal Engine 5 the matrix before
// TemporalAAJitter carries the offset too, so it is not the camera's motion.
bool UnrealJitterNow(const Pass& pass, uint32_t width, uint32_t height, float& x, float& y) noexcept
{
    float values[1024];
    for (uint32_t index = 0; index < pass.sourceCount; ++index)
    {
        const uint32_t floats = ReadSource(pass.sources[index], values);
        if (!floats) continue;
        const live_policy::UnrealView view = live_policy::ReadUnrealView(values, floats, width, height);
        if (!view.found) continue;
        x = view.pixelsX;
        y = view.pixelsY;
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            LogLine(L"game temporal_aa: Unreal Engine's view buffer read at the pass (constant buffer %u of %u, projection at row %d): "
                L"this frame's camera offset (%.4f, %.4f) px of %ux%u as stored", index + 1, pass.sourceCount, view.projection, double(x),
                double(y), width, height);
        return true;
    }
    return false;
}

// A pass judged the frame's temporal anti-aliasing: taken, left out or kept, as live_d3d12.h says. True: the observer
// recorded what goes in its place (and the pass itself where it had to run); the hook records nothing more.
bool TakePass(List* list, ListState& state, const Pass& pass, const live_policy::EffectVerdict& verdict, const PickShape& velocity,
    const PickShape& depth, int depthRead, uint64_t now, uint32_t groupsX, uint32_t groupsY, const Recorder& recorder,
    bool proven, uint64_t layout, const live_policy::SceneRegion& region) noexcept
{
    float jitterX = 0.0f, jitterY = 0.0f, viewX = 0.0f, viewY = 0.0f;
    uint32_t period = 0;
    bool known = false;
    const bool viewKnown = UnrealJitterNow(pass, region.width, region.height, viewX, viewY);
    {
        std::lock_guard taaLock(gTaaMutex);
        TaaState& taa = *gTaa;
        // The frame's candidates for ChooseTaaLocked, each pipeline once.
        if (taa.candidatesFrame != now)
        {
            taa.candidatesFrame = now;
            taa.candidateCount = 0;
        }
        bool listed = false;
        for (uint32_t index = 0; index < taa.candidateCount; ++index) listed = listed || taa.candidates[index].pipeline == state.pipeline;
        if (!listed && taa.candidateCount < std::size(taa.candidates))
            taa.candidates[taa.candidateCount++] = TaaState::Candidate{state.pipeline, pass.reads[verdict.picture].order};
        const bool chosenAlive = taa.chosen && taa.chosenSeen + 1 >= now;
        const bool isChosen = chosenAlive && taa.chosen == state.pipeline;
        if (isChosen) taa.chosenSeen = now;
        // Another pipeline's pass is the anti-aliasing one: this one runs as the game made it, and is none of DLSS's.
        if (chosenAlive && !isChosen) return false;
        // Only the frame's first: an engine that leaves the pass's inputs bound has passes after it that read them too.
        if (taa.current.found && taa.current.frame == now) return false;
        // Two independent temporal passes can sample the same image. Do not
        // use another pass's jitter, including late constant-buffer readbacks.
        if (taa.sampledPipeline != state.pipeline || taa.sampledLayout != layout)
        {
            taa.sampledPipeline = state.pipeline;
            taa.sampledLayout = layout;
            ++taa.generation;
            taa.jitter = taa.remembered = {};
            taa.misses = 0;
            if (taa.history)
                for (uint32_t i = 0; i < kConstantsHistory; ++i) taa.history[i].frame = 0;
        }
        taa.current = TaaFrame{};
        taa.current.frame = now;
        taa.current.generation = taa.generation;
        taa.current.found = true;
        taa.current.kept = true;
        taa.current.sourceCount = pass.sourceCount;
        for (uint32_t index = 0; index < pass.sourceCount; ++index) taa.current.sources[index] = pass.sources[index];
        ++taa.seen;
        known = PredictLocked(taa, now, jitterX, jitterY, period);
        // Read from the game's own buffer for this frame, it needs no prediction.
        if (viewKnown) {
            jitterX = viewX;
            jitterY = viewY;
            known = true;
        }
        // gamecam.1: where the game's constants told no offset, the one this frame's camera was drawn with, read at its
        // depth draws before this pass.
        if (!known) known = CameraJitterNow(now, jitterX, jitterY);
        taa.current.period = period;
        // No pass chosen yet: found and kept (DLSS does not run on top of it), and nothing is taken.
        if (!isChosen || !proven)
        {
            ++taa.kept;
            return false;
        }
    }
    const uint32_t asked = gEffects.load(std::memory_order_acquire);
    const TaaHandler handler = gTaaHandler.load(std::memory_order_acquire);
    const bool eventAsked = gTaaEvent.load(std::memory_order_acquire) && handler != nullptr;
    const bool leaveOut = (asked & kEffectsTaa) != 0;
    const live_policy::EffectRead& picture = pass.reads[verdict.picture];
    // Two equal-sized UAVs can be the displayed image and next frame's
    // history, in either order. Only replace the one the graph traced.
    const auto slot = pass.displayedSlot;
    if (slot >= pass.writeCount || slot >= graph::kWrites) return false;
    auto outputs = live_policy::PlaceTaaOutputs(picture, pass.writes + slot, pass.writeWhole + slot, 1,
        groupsX, groupsY, pass.threads);
    if (outputs.dlss >= 0) outputs.dlss = int(slot);
    outputs.takes <<= slot;
    outputs.others += pass.writeCount - 1;
    bool ran = false, leftOut = false, event = false, warming = false;
    const auto run = [&]() {
        if (ran) return;
        ran = true;
        InsideScope inside;
        recorder();
    };
    const char* why = "";
    const char* eventWhy = "";
    if (!known) why = "waiting";
    else if (!eventAsked && !leaveOut) why = "idle";
    else
    {
        if (eventAsked)
        {
            eventWhy = EventRefusal(state, pass, outputs, depthRead);
            if (!*eventWhy)
            {
                TaaPass offer;
                offer.list = list;
                offer.picture = pass.readResources[verdict.picture];
                offer.pictureFormat = pass.readViews[verdict.picture];
                offer.width = region.width;
                offer.height = region.height;
                offer.left = region.x;
                offer.top = region.y;
                offer.output = pass.writeResources[outputs.dlss];
                offer.outputFormat = pass.writes[outputs.dlss].format;
                offer.outputViewFormat = pass.writeViews[outputs.dlss];
                offer.outputWidth = pass.writes[outputs.dlss].width;
                offer.outputHeight = pass.writes[outputs.dlss].height;
                offer.depth = depth.resource;
                offer.depthFormat = depth.format;
                offer.depthWidth = region.part ? region.width : depth.width;
                offer.depthHeight = region.part ? region.height : depth.height;
                offer.depthDraws = depth.draws;
                offer.reversedKnown = depth.reversedKnown;
                offer.reversed = depth.reversed;
                offer.depthKey = depth.key;
                offer.velocity = velocity.resource;
                offer.velocityFormat = velocity.viewFormat;
                offer.velocityWidth = region.part ? region.width : velocity.width;
                offer.velocityHeight = region.part ? region.height : velocity.height;
                offer.velocityDraws = velocity.draws;
                offer.velocityKey = velocity.key;
                offer.jitterX = jitterX;
                offer.jitterY = jitterY;
                offer.period = period;
                // Outputs DLSS's image does not go over (a reduced copy for the game's bloom) are the pass's to write.
                if (outputs.others) run();
                TaaAnswer answer = TaaAnswer::eRefused;
                {
                    InsideScope inside;
                    answer = handler(offer);
                    RestoreBindings(list, state);
                }
                if (answer == TaaAnswer::eDone) leftOut = event = true;
                else if (answer == TaaAnswer::eNotRun)
                {
                    warming = true;
                    run();
                }
                else eventWhy = "the feed refused it";
            }
        }
        if (!leftOut && !warming && leaveOut && !region.part && (!eventAsked || !pass.compute))
        {
            why = CopyPicture(list, state, pass, verdict.picture, outputs, run);
            leftOut = !*why;
        }
        else if (!leftOut && !warming) why = "refused";
    }
    std::lock_guard taaLock(gTaaMutex);
    TaaState& taa = *gTaa;
    if (taa.current.frame == now)
    {
        taa.current.leftOut = leftOut;
        taa.current.kept = !leftOut;
        taa.current.event = event;
        taa.current.jitterX = jitterX;
        taa.current.jitterY = jitterY;
        taa.current.width = region.width;
        taa.current.height = region.height;
        taa.current.outputWidth = pass.writes[slot].width;
        taa.current.outputHeight = pass.writes[slot].height;
    }
    if (leftOut) ++(event ? taa.events : taa.left);
    else if (warming) ++taa.warming;
    else ++taa.kept;
    // Each outcome once, with what the pass reads and writes.
    const uint32_t outcome = event ? kTaaLoggedEvent : leftOut ? kTaaLoggedLeft : warming ? kTaaLoggedWarming
        : !known ? kTaaLoggedWaiting : !std::strcmp(why, "idle") ? kTaaLoggedIdle : kTaaLoggedRefused;
    if (!(taa.outcomes & outcome))
    {
        taa.outcomes |= outcome;
        char from[32]{}, to[32]{};
        FormatText(picture.format, from, sizeof(from));
        FormatText(pass.writes[0].format, to, sizeof(to));
        LogLine(L"game temporal_aa (a %ls pass) reads this frame's picture %ux%u %hs (%u textures read, %u histories) and writes %u "
            L"output(s), the first %ux%u %hs; outputs the picture takes 0x%X, DLSS's %d, others %u: %hs%hs%hs%hs",
            pass.compute ? L"compute" : L"full-screen", picture.width, picture.height, from, pass.readCount, verdict.histories,
            pass.writeCount, pass.writes[0].width, pass.writes[0].height, to, outputs.takes, outputs.dlss, outputs.others,
            event ? "DLSS takes its place (its image goes into the pass's output on the game's list)"
            : leftOut ? "left out (the picture it reads copied over its outputs; DLSS runs at the present)"
            : warming ? "kept while DLSS warms up at its place"
            : !known ? "kept until its camera offset is found in its constants"
            : !std::strcmp(why, "idle") ? "kept (GameTaa=1, or DLSS not running)" : "KEPT: ",
            leftOut || warming || !known || !std::strcmp(why, "idle") ? "" : why,
            *eventWhy ? "; the TAA event: " : "", eventWhy);
    }
    return leftOut || ran;
}

// ---------------------------------------------------------------- MFG Unlock: FSR 2 built into the engine
// The order of its passes on one list, whichever of FSR 2's versions it was made from:
//   the luminance pyramid reads the scene's picture alone and writes a 1x1 exposure among its mips;
//   the first pass after it that reads the vectors (two channels) and the depth (one) at the picture's size;
//   the accumulation reads that size and an image of the screen's size, and writes one of the screen's size;
//   the sharpening reads the accumulated image and writes another of that size, in groups of 16x16 pixels.
// Anything out of place ends the chain, and the game's own passes run as they were made.
std::atomic<game_inputs::CallHandler> gUpscalerHandler{nullptr};
std::atomic<uint64_t> gBuiltFrame{0};               // the last frame whose chain went to the handler
std::mutex gBuiltMutex;
const char* gBuiltWhy = "";
uint32_t gBuiltLogs = 0;

void NoteBuilt(const char* why, const BuiltUpscaler& chain, const float* values = nullptr, uint32_t floats = 0) noexcept
{
    {
        std::lock_guard lock(gBuiltMutex);
        if (!std::strcmp(why, gBuiltWhy) || gBuiltLogs >= 24) return;
        gBuiltWhy = why;
        ++gBuiltLogs;
    }
    LogLine(L"game upscaler: FSR 2 in the engine, %ux%u -> %ux%u: %hs", chain.width, chain.height, chain.outWidth, chain.outHeight, why);
    if (!values) return;
    char line[1200]{};
    size_t used = 0;
    for (uint32_t index = 0; index < floats && index < 48 && used + 32 < sizeof(line); ++index) {
        uint32_t whole = 0;
        std::memcpy(&whole, values + index, sizeof(whole));
        const int wrote = whole < 65536 ? std::snprintf(line + used, sizeof(line) - used, " %u", whole)
            : std::snprintf(line + used, sizeof(line) - used, " %.6g", double(values[index]));
        if (wrote > 0) used += size_t(wrote);
    }
    LogLine(L"game upscaler: its constants (%u floats):%hs", floats, line);
}

const char* BuiltRefusal(const ListState& state, const Pass& pass) noexcept
{
    if (state.overflowed) return "its list holds more than is followed";
    if (state.inPass || state.predicated) return "a render pass or a predicate is open on its list";
    if (pass.writeSimultaneous[0]) return "its output allows simultaneous access";
    if (!gTaaHooked.load(std::memory_order_acquire)) return "the hooks that put the list's bindings back are not placed";
    if (!state.pipelineKnown || !state.pipeline || !state.heapCount || state.bundled) return "the list's pipeline or heaps are not known";
    if (!state.compute.signature || !state.compute.layout || (state.graphics.signature && !state.graphics.layout))
        return "a root signature on the list is not known";
    if (state.enhancedBarriers) return "its list uses enhanced barriers";
    return nullptr;
}

// True: DLSS's image is in the pass's output, and the pass is not recorded.
bool OnBuiltUpscaler(List* list, ListState& state, const Pass& pass, const PickShape& depth, uint32_t groupsX, uint32_t groupsY, uint64_t now) noexcept
{
    const game_inputs::CallHandler handler = gUpscalerHandler.load(std::memory_order_acquire);
    BuiltUpscaler& chain = state.built;
    if (!handler || !pass.compute) return false;
    if (chain.stage && chain.frame != now) chain = {};
    // One of the textures DLSS would read is written again: it no longer holds what the chain read.
    if (chain.stage) for (uint32_t index = 0; index < pass.writeCount; ++index)
        if (pass.writeResources[index] == chain.color || (chain.stage > 1 && (pass.writeResources[index] == chain.depth
            || pass.writeResources[index] == chain.motion))) { chain = {}; break; }

    // The pyramid. A game's own exposure pass looks the same, so the last one before the inputs counts.
    if (chain.stage < 2)
    {
        bool one = false;
        int picture = -1;
        uint32_t pictures = 0;
        for (uint32_t index = 0; index < pass.writeCount; ++index) one = one || (pass.writes[index].width == 1 && pass.writes[index].height == 1);
        for (uint32_t index = 0; one && index < pass.readCount; ++index)
            if (pass.readWhole[index] && live_policy::PictureFormat(pass.readViews[index]) && pass.reads[index].width >= 320
                && pass.reads[index].height >= 180 && !pass.readSimultaneous[index]) { picture = int(index); ++pictures; }
        if (pictures == 1)
        {
            chain = {};
            chain.stage = 1;
            chain.frame = now;
            chain.color = pass.readResources[picture];
            chain.width = pass.reads[picture].width;
            chain.height = pass.reads[picture].height;
            return false;
        }
    }
    if (chain.stage == 1)
    {
        int motion = -1, deep = -1;
        uint32_t motions = 0, depths = 0;
        for (uint32_t index = 0; index < pass.readCount; ++index)
        {
            if (!pass.readWhole[index] || pass.readSimultaneous[index] || pass.reads[index].width != chain.width
                || pass.reads[index].height != chain.height || pass.readResources[index] == chain.color) continue;
            const DXGI_FORMAT view = pass.readViews[index];
            if (view == DXGI_FORMAT_R16G16_FLOAT || view == DXGI_FORMAT_R32G32_FLOAT || view == DXGI_FORMAT_R16G16_SNORM) { motion = int(index); ++motions; }
            else if (view == DXGI_FORMAT_R32_FLOAT || view == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || view == DXGI_FORMAT_R24_UNORM_X8_TYPELESS
                || view == DXGI_FORMAT_R16_UNORM) { deep = int(index); ++depths; }
        }
        if (motions != 1 || depths != 1) return false;
        chain.stage = 2;
        chain.motion = pass.readResources[motion];
        chain.depth = pass.readResources[deep];
        return false;
    }
    if (chain.stage == 2)
    {
        if (pass.readCount < 4) return false;
        for (uint32_t index = 0; index < pass.writeCount; ++index)
        {
            const live_policy::EffectWrite& write = pass.writes[index];
            const float x = float(write.width) / float(chain.width), y = float(write.height) / float(chain.height);
            if (x < 1.1f || x > 3.2f || std::fabs(x - y) > 0.03f * x || !live_policy::PictureFormat(pass.writeViews[index])
                || !live_policy::CoversImage(groupsX, groupsY, write.width, write.height, pass.threads)) continue;
            bool history = false, scene = false;
            for (uint32_t at = 0; at < pass.readCount; ++at)
            {
                history = history || (pass.reads[at].width == write.width && pass.reads[at].height == write.height);
                scene = scene || (pass.reads[at].width == chain.width && pass.reads[at].height == chain.height);
            }
            if (!history || !scene) continue;
            chain.stage = 3;
            chain.accumulated = pass.writeResources[index];
            chain.outWidth = write.width;
            chain.outHeight = write.height;
            return false;
        }
        return false;
    }
    if (chain.stage != 3) return false;
    bool reads = false;
    for (uint32_t index = 0; index < pass.readCount; ++index) reads = reads || pass.readResources[index] == chain.accumulated;
    if (!reads) return false;
    const BuiltUpscaler made = chain;
    chain = {};
    if (pass.writeCount != 1 || pass.unknownWrites || pass.writes[0].width != made.outWidth || pass.writes[0].height != made.outHeight
        || !pass.writeWhole[0] || pass.writeResources[0] == made.accumulated || groupsX != (made.outWidth + 15) / 16
        || groupsY != (made.outHeight + 15) / 16)
    {
        NoteBuilt("the pass after its accumulation is not its sharpening (sharpening switched off?)", made);
        return false;
    }
    if (const char* const why = BuiltRefusal(state, pass)) { NoteBuilt(why, made); return false; }
    if (made.lost) { NoteBuilt("the memory of its picture, depth or vectors was given to another texture", made); return false; }
    // Its numbers, from whichever of the pass's constant buffers is FSR's; the sharpening has it bound beside its own.
    live_policy::Fsr2Constants numbers;
    float values[1024]{};
    uint32_t floats = 0;
    for (uint32_t index = 0; index < pass.sourceCount && !numbers.found; ++index)
    {
        const ConstantSource& source = pass.sources[index];
        if (source.kind == 1)
        {
            floats = source.count;
            std::memcpy(values, source.values, sizeof(uint32_t) * source.count);
        }
        else floats = ReadSource(source, values);
        numbers = live_policy::ReadFsr2(values, floats, made.width, made.height, made.outWidth, made.outHeight);
    }
    if (!numbers.found) numbers = made.numbers;
    if (!numbers.found)
    {
        NoteBuilt(made.floats ? "its constants are not laid out as FSR 2's" : "its constants could not be read", made, made.values, made.floats);
        return false;
    }
    game_inputs::Call call;
    call.runtime = game_inputs::Runtime::eFsr2;
    call.list = list;
    // A texture with no barrier since it was read in compute is still in a state compute can read.
    const auto image = [&](ID3D12Resource* resource, uint32_t width, uint32_t height, game_inputs::Image12& out) {
        const auto found = state.states.find(resource);
        out.resource = resource;
        out.state = found == state.states.end() ? uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) : found->second;
        out.width = width;
        out.height = height;
    };
    image(made.color, numbers.renderWidth, numbers.renderHeight, call.color);
    image(made.depth, numbers.renderWidth, numbers.renderHeight, call.depth);
    image(made.motion, numbers.renderWidth, numbers.renderHeight, call.motion);
    image(pass.writeResources[0], made.outWidth, made.outHeight, call.output);
    call.output.state = uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    call.jitterX = numbers.jitterX;
    call.jitterY = numbers.jitterY;
    call.motionScaleX = numbers.scaleX * float(numbers.renderWidth);
    call.motionScaleY = numbers.scaleY * float(numbers.renderHeight);
    call.flagsKnown = depth.reversedKnown;
    call.inverted = depth.reversed;
    const uint64_t before = gBuiltFrame.exchange(now, std::memory_order_acq_rel);
    call.reset = before + 1 != now;
    game_inputs::Answer answer = game_inputs::Answer::eNotTaken;
    {
        InsideScope inside;
        answer = handler(call);
        RestoreBindings(list, state);
    }
    const char* const said = answer == game_inputs::Answer::eReplaced ? "DLSS takes its place"
        : answer == game_inputs::Answer::eTaken ? "its inputs feed the generator, and its own picture stays" : "the feed did not take it";
    NoteBuilt(said, made, made.values, made.floats);
    static std::atomic<bool> told{false};
    if (!told.exchange(true))
        LogLine(L"game upscaler: read as FSR 2 layout %u: render %ux%u, jitter (%.4f, %.4f) px, vector scale (%.6f, %.6f), reversed=%d/%d, "
            L"states colour 0x%X depth 0x%X vectors 0x%X", numbers.layout, numbers.renderWidth, numbers.renderHeight, double(numbers.jitterX),
            double(numbers.jitterY), double(numbers.scaleX), double(numbers.scaleY), int(call.flagsKnown), int(call.inverted), call.color.state,
            call.depth.state, call.motion.state);
    return answer == game_inputs::Answer::eReplaced;
}

// Every pass of the chain binds FSR's constants: read at whichever holds them, for the last one, which may not.
void ReadBuiltConstants(ListState& state, const Pass& pass) noexcept
{
    BuiltUpscaler& chain = state.built;
    if (chain.stage != 3 || chain.numbers.found) return;
    for (uint32_t index = 0; index < pass.sourceCount && !chain.numbers.found; ++index)
    {
        const ConstantSource& source = pass.sources[index];
        float values[1024]{};
        uint32_t floats = source.kind == 1 ? source.count : ReadSource(source, values);
        if (source.kind == 1) std::memcpy(values, source.values, sizeof(uint32_t) * source.count);
        if (!floats) continue;
        chain.numbers = live_policy::ReadFsr2(values, floats, chain.width, chain.height, chain.outWidth, chain.outHeight);
        if (chain.numbers.found || floats > chain.floats)
        {
            chain.floats = (std::min)(floats, uint32_t(std::size(chain.values)));
            std::memcpy(chain.values, values, sizeof(float) * chain.floats);
        }
    }
}

// A pass about to be recorded while the feed watches: what it reads and writes, judged as the DirectX 11 observer
// judges its own (live_policy::JudgeComputeEffect for a dispatch, JudgeEffect for a full-screen draw), and taken or
// left out where it is the frame's anti-aliasing. `groupsX`, `groupsY`: a dispatch's thread groups (0, 0: a draw).
// True: the hook records nothing more.
bool OnPass(List* list, bool compute, uint32_t groupsX, uint32_t groupsY, const Recorder& recorder) noexcept
try
{
    ListState* const state = OpenList(list);
    if (!state) return false;
    const cost::Timer timer(cost::kPasses);
    const uint64_t now = gRecordFrame.load(std::memory_order_acquire);
    Pass pass;
    if (!GatherPass(*state, compute, pass, now))
    {
        gPassesUnknownRoot.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // A draw writes its colour targets.
    if (!compute)
    {
        for (const auto& view : state->colours)
            if (view.kind == Binding::eColour) AddWrite(pass,view);
    }
    // unrealup.3: which texture holds the scene's vectors comes before the pass is described. Their size is the scene's,
    // and it tells an effect smoothed at a reduced size from the anti-aliasing (graph::Describe).
    PickShape velocity, depth;
    graph::Id tracedPipeline = 0;
    uint64_t tracedLayout = 0;
    graph::Outputs tracedOutputs;
    uint32_t displayedSlot = graph::kWrites;
    {
        SrwShared guard(gPicksLock);
        velocity = gVelocityShape;
        depth = gDepthShape;
        tracedPipeline = gTracedPipeline;
        tracedLayout = gTracedLayout;
        tracedOutputs = gTracedOutputs;
        displayedSlot = gDisplayedSlot;
    }
    TraceUpscaler(pass, state->pipeline, list, depth, velocity, groupsX, groupsY, now);
    if (compute && recorder.c == 1 && OnBuiltUpscaler(list, *state, pass, depth, groupsX, groupsY, now))
    {
        for (uint32_t index = 0; index < pass.writeCount; ++index) NoteWritten(pass.writes[index].id, 0);
        return true;
    }
    if (compute) ReadBuiltConstants(*state, pass);
    int depthRead = -1, motionRead = -1;
    bool touches = false;
    if (velocity.resource && pass.writeCount)
    {
        for (uint32_t index = 0; index < pass.readCount; ++index)
        {
            live_policy::EffectRead& read = pass.reads[index];
            read.vectors = pass.readResources[index] == velocity.resource && pass.readWhole[index];
            if (read.vectors) motionRead = int(index);
            touches = touches || read.vectors;
            if (depth.resource && pass.readResources[index] == depth.resource && pass.readWhole[index]) depthRead = int(index);
        }
        // V1.8.1: the motion vectors may be in another texture of the pick's kind this frame (UpdatePicksLocked): the one
        // such texture the pass reads that was drawn this frame. Never in a format a picture could have.
        if (motionRead < 0 && !live_policy::PictureFormat(velocity.viewFormat))
        {
            int other = -1;
            uint32_t others = 0;
            for (uint32_t index = 0; index < pass.readCount; ++index)
                if (pass.readWhole[index] && pass.reads[index].drawn && pass.readViews[index] == velocity.viewFormat
                    && pass.reads[index].width == velocity.width && pass.reads[index].height == velocity.height
                    && pass.readResources[index] != depth.resource && Interesting(pass.readResources[index]))
                {
                    other = int(index);
                    ++others;
                }
            if (others == 1)
            {
                motionRead = other;
                velocity.resource = pass.readResources[other];
                pass.reads[other].vectors = true;
                touches = true;
            }
        }
    }
    auto edge = graph::Describe(compute, reinterpret_cast<uintptr_t>(state->pipeline),
        pass.reads, pass.readCount, pass.writes, pass.writeCount);
    if (!compute && state->depth >= 0 && size_t(state->depth) < state->targets.size()) {
        const auto& dsv = state->targets[state->depth];
        edge.depth = GraphId(dsv.resource,dsv.Sub());
        edge.preserves = true;
    }
    // V1.8.1: an indexed quad may as well be a piece of the interface: it replaces what is below it only where its
    // pipeline is known to write every pixel of the whole target.
    if (!compute && recorder.record == &RecordIndexedDraw && !edge.preserves) {
        const PipelineInfo* const info = FindPipeline(state->pipeline);
        edge.preserves = !(info && info->blend == layers::Draw::Opaque && pass.writeCount
            && layers::Full(state->outputViewport, pass.writes[0].width, pass.writes[0].height));
    }
    if (!pass.plain || pass.unknownWrites || state->predicated || state->bundled) edge.clipped = true;
    for (uint32_t index = 0; index < pass.readCount; ++index) {
        if (auto* resource = pass.readResources[index]; resource && Interesting(resource)) {
            Flush(*state);
            Push(*state, EventKind::eAccess, 0, Subject(resource));
        }
    }
    // An observed UAV write invalidates a previously drawn render-target image.
    // It is not a new target without an independently qualified view.
    if (compute) for (uint32_t index = 0; index < pass.writeCount; ++index) {
        if (IsOutput(pass.writeResources[index])) { state->outputTouched = true; state->overlay.Clear(); }
        if (auto* resource = pass.writeResources[index]; resource && Interesting(resource)) {
            Flush(*state);
            Push(*state, EventKind::eGone, 0, Subject(resource));
        }
    }
    state->trace.Record(edge);
    const char* const untraced = !tracedPipeline ? "no pass is traced back from the screen yet"
        : edge.pipeline != tracedPipeline || edge.shape != tracedLayout ? "another pass is the one traced back from the screen"
        : !edge.temporal || edge.clipped ? "not everything it reads and writes is known"
        : !tracedOutputs.Feeds(edge) ? "its history is not the image last shown"
        : displayedSlot >= pass.writeCount || displayedSlot >= graph::kWrites ? "which of its outputs is shown is not known" : "";
    const bool allowPipeline = !*untraced;
    if (allowPipeline) pass.displayedSlot = displayedSlot;
    bool handled = false;
    if (velocity.resource && pass.writeCount)
    {
        live_policy::EffectVerdict verdict = compute
            ? live_policy::JudgeComputeEffect(pass.reads, pass.readCount, pass.writes, pass.writeCount, velocity.width, velocity.height)
            : live_policy::JudgeEffect(pass.reads, pass.readCount, pass.writes, pass.writeCount, velocity.width, velocity.height);
        if (!pass.plain) verdict.effect = live_policy::GameEffect::eNone;
        gPassesJudged.fetch_add(1, std::memory_order_relaxed);
        if (touches)
        {
            gPassesTouching.fetch_add(1, std::memory_order_relaxed);
            TracePass(pass, state->pipeline, verdict, velocity, now, edge);
        }
        if (verdict.effect == live_policy::GameEffect::eTemporalAa && verdict.picture >= 0) {
            const auto& picture = pass.reads[verdict.picture];
            live_policy::SceneRegion region{picture.width,picture.height};
            bool proven = allowPipeline && state->direct && !state->overflowed && !state->inPass
                && !state->trace.Incomplete() && verdict.pictures == 1 && !pass.unknownWrites
                && motionRead >= 0 && pass.reads[motionRead].drawn && pass.readWhole[verdict.picture]
                && !pass.readSimultaneous[verdict.picture] && !pass.readSimultaneous[motionRead]
                && pass.readViews[motionRead] == velocity.viewFormat;
            if (proven && compute) {
                proven = recorder.c == 1 && depthRead >= 0 && pass.reads[depthRead].drawn
                    && !pass.readSimultaneous[depthRead]
                    && live_policy::CoversImage(groupsX,groupsY,pass.writes[pass.displayedSlot].width,
                        pass.writes[pass.displayedSlot].height,pass.threads);
                if (proven) {
                    const auto window = pass.readWindow[depthRead];
                    live_policy::SceneRegion depthRegion{}, motionRegion{};
                    proven = live_policy::WindowVotes::Decode(window,depth.width,depth.height,depthRegion)
                        && live_policy::WindowVotes::Decode(pass.readWindow[motionRead],velocity.width,velocity.height,motionRegion);
                    if (proven && (depthRegion.part || motionRegion.part)) {
                        // No guessing the scene origin from the allocated size or a previous frame. V1.8.1: a picture
                        // last written by a compute pass has no viewport of its own; from the corner it can only be the
                        // depth's and the vectors'.
                        const auto shown = pass.readWindow[verdict.picture];
                        proven = depthRegion.part && motionRegion.part && depth.width == picture.width
                            && depth.height == picture.height && window == pass.readWindow[motionRead]
                            && (window == shown || (!shown && !depthRegion.x && !depthRegion.y));
                        if (proven) region = depthRegion;
                    } else if (proven && pass.readWindow[verdict.picture]) {
                        proven = live_policy::WindowVotes::Decode(pass.readWindow[verdict.picture],picture.width,picture.height,region)
                            && !region.part;
                    }
                    // V1.8.1: where the viewports do not tell, Unreal Engine's view buffer at the pass does.
                    if (!proven && depth.width == picture.width && depth.height == picture.height && velocity.width == picture.width
                        && velocity.height == picture.height && UnrealRegionNow(pass,picture.width,picture.height,region))
                        proven = true;
                    if (!proven) region = {picture.width,picture.height};
                }
            } else if (proven) {
                proven = pass.writeCount == 1 && layers::Full(state->outputViewport,pass.writes[0].width,pass.writes[0].height);
            }
            NoteUnproven(proven ? nullptr : *untraced ? untraced : "its inputs, outputs or size do not qualify", pass, verdict,
                depthRead, motionRead, groupsX, groupsY);
            handled = TakePass(list, *state, pass, verdict, velocity, depth, depthRead, now, groupsX, groupsY, recorder, proven, edge.shape, region);
        }
    }
    // What it writes is drawn into this frame (by it, or by what took its place).
    const auto& vp = state->outputViewport;
    const auto window = compute ? 0 : live_policy::WindowVotes::Pack(vp.TopLeftX,vp.TopLeftY,vp.Width,vp.Height);
    for (uint32_t index = 0; index < pass.writeCount; ++index) NoteWritten(pass.writes[index].id,window);
    return handled;
}
catch (...) { return false; }

// Every list and queue hook: one atomic load, then the original, while no chain is attached. The calls the jitter
// works in load its gate as well, and do nothing more while that is down.
template<int W> HRESULT STDMETHODCALLTYPE HookClose(List* list)
{
    if (Active()) OnClose(list);
    else if (Jittering()) OnJitterGone(list);
    return Original<CloseFn, W, kClose>()(list);
}
template<int W> HRESULT STDMETHODCALLTYPE HookReset(List* list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pipeline)
{
    const HRESULT result = Original<ResetFn, W, kReset>()(list, allocator, pipeline);
    if (FAILED(result)) return result;
    if (Active()) OnReset(list, pipeline);
    else if (Jittering()) OnJitterGone(list);
    return result;
}
// The two hooks only the jitter needs (the first also tells the anti-aliasing pass's bindings, d3d12taa.1).
template<int W> void STDMETHODCALLTYPE HookClearState(List* list, ID3D12PipelineState* pipeline)
{
    if (Active()) OnStateCleared(list, pipeline);
    if (Jittering()) OnJitterClearState(list);
    Original<ClearStateFn, W, kClearState>()(list, pipeline);
}
template<int W> void STDMETHODCALLTYPE HookRSSetViewports(List* list, UINT count, const D3D12_VIEWPORT* viewports)
{
    if (Active()) if (ListState* const state = OpenList(list))
        ObserveViewport(*state, count == 1 && viewports ? viewports[0] : D3D12_VIEWPORT{});
    if (Jittering() && OnJitterViewports(list, count, viewports, Original<ViewportsFn, W, kRSSetViewports>())) return;
    Original<ViewportsFn, W, kRSSetViewports>()(list, count, viewports);
}
template<int W> void STDMETHODCALLTYPE HookDrawInstanced(List* list, UINT vertices, UINT instances, UINT startVertex, UINT startInstance)
{
    if (Active())
    {
        OnDraw(list, 1, vertices, instances);
        // A full-screen-shaped draw while the feed watches the game's passes (d3d12taa.1).
        if (Watching() && census_policy::FullscreenDraw(vertices, instances))
        {
            Recorder recorder;
            recorder.record = &RecordDraw;
            recorder.original = gTrampoline<W, kDrawInstanced>;
            recorder.list = list;
            recorder.a = vertices;
            recorder.b = instances;
            recorder.c = startVertex;
            recorder.d = startInstance;
            if (OnPass(list, false, 0, 0, recorder)) return;
        }
    }
    Original<DrawInstancedFn, W, kDrawInstanced>()(list, vertices, instances, startVertex, startInstance);
}
template<int W> void STDMETHODCALLTYPE HookDrawIndexedInstanced(List* list, UINT indices, UINT instances, UINT startIndex, INT baseVertex, UINT startInstance)
{
    if (Active())
    {
        OnDraw(list, 1, indices, instances);
        // V1.8.1: Unreal Engine draws its full-screen passes from an index buffer (a triangle or a quad, no depth bound).
        // Without them nothing leads from the screen back to its anti-aliasing.
        if (Watching() && indices >= 3 && census_policy::FullscreenDraw(indices, instances))
        {
            const ListState* const state = OpenList(list);
            if (state && !state->handles[8])
            {
                Recorder recorder;
                recorder.record = &RecordIndexedDraw;
                recorder.original = gTrampoline<W, kDrawIndexedInstanced>;
                recorder.list = list;
                recorder.a = indices;
                recorder.b = instances;
                recorder.c = startIndex;
                recorder.base = baseVertex;
                recorder.d = startInstance;
                if (OnPass(list, false, 0, 0, recorder)) return;
            }
        }
    }
    Original<DrawIndexedInstancedFn, W, kDrawIndexedInstanced>()(list, indices, instances, startIndex, baseVertex, startInstance);
}
template<int W> void STDMETHODCALLTYPE HookResourceBarrier(List* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (Active()) OnBarriers(list, count, barriers);
    Original<ResourceBarrierFn, W, kResourceBarrier>()(list, count, barriers);
}
template<int W> void STDMETHODCALLTYPE HookExecuteBundle(List* list, ID3D12GraphicsCommandList* bundle)
{
    if (Active())
    {
        OnDraw(list, 1);   // what a bundle draws is not followed: it counts as one
        OnBundle(list);
    }
    Original<ExecuteBundleFn, W, kExecuteBundle>()(list, bundle);
}
template<int W> void STDMETHODCALLTYPE HookOMSetRenderTargets(List* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles, BOOL singleRange, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    if (Active()) OnBind(list, count, handles, singleRange, depth);
    if (Jittering()) OnJitterBind(list, depth ? depth->ptr : 0, Original<ViewportsFn, W, kRSSetViewports>());
    Original<TargetsFn, W, kOMSetRenderTargets>()(list, count, handles, singleRange, depth);
}
template<int W> void STDMETHODCALLTYPE HookClearDepthStencilView(List* list, D3D12_CPU_DESCRIPTOR_HANDLE handle, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT rects, const D3D12_RECT* rect)
{
    if (Active()) OnClearDepth(list, handle.ptr, flags, depth, rects);
    Original<ClearDsvFn, W, kClearDepthStencilView>()(list, handle, flags, depth, stencil, rects, rect);
}
template<int W> void STDMETHODCALLTYPE HookSetPredication(List* list, ID3D12Resource* predicate, UINT64 offset, D3D12_PREDICATION_OP operation)
{
    if (Active()) if (auto* state = OpenList(list)) state->predicated = predicate != nullptr;
    Original<decltype(&HookSetPredication<W>), W, kSetPredication>()(list,predicate,offset,operation);
}

void OnClearColour(List* list, SIZE_T handle, UINT rects) noexcept
try
{
    ListState* state = OpenList(list);
    if (!state) return;
    Flush(*state);
    BindingView colour;
    if (LookupBinding(handle,gRtvIncrement.load(std::memory_order_relaxed),colour) && colour.kind == Binding::eColour) {
        if (IsOutput(colour.resource)) { state->outputTouched = true; state->overlay.Clear(); }
        state->trace.Transfer(reinterpret_cast<uintptr_t>(colour.resource),0,graph::Kind::Clear);
    }
    ViewEntry view;
    if (!Lookup(*state,handle,view) || view.kind != Kind::eVelocity) return;
    const int32_t index = TargetIndex(*state,view);
    if (index < 0) return;
    if (!rects) KeepAttachment(list,*state,index);
    Push(*state,EventKind::eWipe,0,uint64_t(index));
}
catch (...) {}

template<int W> void STDMETHODCALLTYPE HookClearRenderTargetView(List* list, D3D12_CPU_DESCRIPTOR_HANDLE handle,
    const FLOAT* values, UINT count, const D3D12_RECT* rectangles)
{
    if (Active()) OnClearColour(list,handle.ptr,count);
    Original<decltype(&HookClearRenderTargetView<W>), W, kClearRenderTargetView>()(list,handle,values,count,rectangles);
}

template<int W> void STDMETHODCALLTYPE HookDiscardResource(List* list, ID3D12Resource* resource, const D3D12_DISCARD_REGION* region)
{
    if (Active()) OnDiscardResource(list, resource, region);
    Original<DiscardResourceFn, W, kDiscardResource>()(list, resource, region);
}
template<int W> void STDMETHODCALLTYPE HookExecuteIndirect(List* list, ID3D12CommandSignature* signature, UINT maxCount, ID3D12Resource* arguments, UINT64 argumentOffset, ID3D12Resource* counts, UINT64 countOffset)
{
    // How many it really draws is on the GPU. With a count buffer it is one; without, the most it can.
    if (Active()) OnDraw(list, counts ? 1u : std::min<UINT>(maxCount, kMaxIndirectDraws));
    Original<ExecuteIndirectFn, W, kExecuteIndirect>()(list, signature, maxCount, arguments, argumentOffset, counts, countOffset);
}
template<int W> void STDMETHODCALLTYPE HookBeginRenderPass(List4* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* targets, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth, D3D12_RENDER_PASS_FLAGS flags)
{
    if (Active()) OnRenderPassBegin(list, count, targets, depth, flags);
    if (Jittering()) OnJitterBind(list, depth ? depth->cpuDescriptor.ptr : 0, Original<ViewportsFn, W, kRSSetViewports>());
    Original<BeginRenderPassFn, W, kBeginRenderPass>()(list, count, targets, depth, flags);
}
template<int W> void STDMETHODCALLTYPE HookEndRenderPass(List4* list)
{
    if (Active()) OnRenderPassEnd(list);
    if (Jittering()) OnJitterBind(list, 0, Original<ViewportsFn, W, kRSSetViewports>());   // nothing is bound after a pass
    Original<EndRenderPassFn, W, kEndRenderPass>()(list);
}
template<int W> void STDMETHODCALLTYPE HookDispatchMesh(List6* list, UINT x, UINT y, UINT z)
{
    if (Active()) OnDraw(list, 1);
    Original<DispatchMeshFn, W, kDispatchMesh>()(list, x, y, z);
}
template<int W> void STDMETHODCALLTYPE HookEnhancedBarrier(List7* list, UINT32 groups, const D3D12_BARRIER_GROUP* barriers)
{
    if (Active()) OnEnhancedBarrier(list, groups, barriers);
    Original<EnhancedBarrierFn, W, kBarrier>()(list, groups, barriers);
}

HRESULT STDMETHODCALLTYPE HookCreateCommandList(ID3D12Device* device, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* pipeline, REFIID riid, void** list)
{
    const HRESULT result = Original<CreateCommandListFn, 2, kCreateCommandList>()(device, nodeMask, type, allocator, pipeline, riid, list);
    if (Active() && SUCCEEDED(result) && list) OnListCreated(type, *list, pipeline);
    return result;
}

// The view hooks always run: a view made while nothing is attached is still the view the game draws through later.
// Heap types other than RTV and DSV, the overwhelmingly common copies, leave after one compare; CBV/SRV/UAV copies go to
// the anti-aliasing pass's table (d3d12taa.1).
void STDMETHODCALLTYPE HookCreateRtv(ID3D12Device* device, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    Original<CreateRtvFn, 2, kCreateRenderTargetView>()(device, resource, desc, handle);
    OnTargetView(resource, desc, handle.ptr);
    OnColourView(resource, desc, handle.ptr);
}
void STDMETHODCALLTYPE HookCreateDsv(ID3D12Device* device, ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    Original<CreateDsvFn, 2, kCreateDepthStencilView>()(device, resource, desc, handle);
    OnDepthView(resource, desc, handle.ptr);
}
// ---- mipbias.1: the game's samplers while the feed's DLSS upscales (SetMipBias) ----
// A sampler descriptor is written by CreateSampler (ID3D12Device11::CreateSampler2) or copied, and the GPU reads it from
// a shader-visible heap whenever a list that uses it runs. So the bias goes in where the game writes a descriptor, never
// into one already written: a sampler mip_bias::Classify says is a material's is made with the bias in force added to
// its own, and where the game copies one it made (CopyDescriptors, CopyDescriptorsSimple), the copy is written again
// with the same call's timing if the descriptor it came from carries another bias. A game that copies its samplers into
// place as it binds them takes a new bias at once; one that wrote them into place before DLSS upscaled keeps its own
// until it writes them again (a level load, a settings change). Static samplers are part of a root signature, which
// the game made once and which a shader's own root signature must match: left alone.
//
// Kept: for each CPU handle the game last wrote a material's sampler at with CreateSampler(2), its description and the
// bias that descriptor carries. Any other write there (a copy, a sampler of another kind, one of ours) takes the entry
// out, so a handle that comes back holding another descriptor is never written over with the old one; a copy of a copy
// goes on as it is. Without CreateSampler2's hook on a runtime that has it, no handle could be trusted: nothing is done.
//
// D3D12_SAMPLER_DESC2 and ID3D12Device11 (Agility SDK 1.608 on), declared here: the Windows SDK this builds with may not
// have them. The border colour is kept as its bits (floats or uints, by Flags).
struct SamplerDesc2
{
    D3D12_FILTER Filter;
    D3D12_TEXTURE_ADDRESS_MODE AddressU, AddressV, AddressW;
    FLOAT MipLODBias;
    UINT MaxAnisotropy;
    D3D12_COMPARISON_FUNC ComparisonFunc;
    UINT BorderColor[4];
    FLOAT MinLOD, MaxLOD;
    UINT Flags;
};
static_assert(sizeof(SamplerDesc2) == 56 && offsetof(SamplerDesc2, MinLOD) == 44 && offsetof(SamplerDesc2, Flags) == 52,
    "D3D12_SAMPLER_DESC2's layout");
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
static_assert(sizeof(SamplerDesc2) == sizeof(D3D12_SAMPLER_DESC2) && offsetof(SamplerDesc2, Flags) == offsetof(D3D12_SAMPLER_DESC2, Flags),
    "the SDK's D3D12_SAMPLER_DESC2");
#endif
static_assert(sizeof(D3D12_SAMPLER_DESC) == 52 && offsetof(D3D12_SAMPLER_DESC, MinLOD) == 44, "D3D12_SAMPLER_DESC's layout");
// {5405C344-D457-444E-B4DD-2366E45AEE39}: IID_ID3D12Device11.
constexpr GUID kDevice11Guid = {0x5405c344, 0xd457, 0x444e, {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}};
using CreateSamplerFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateSampler2Fn = void(STDMETHODCALLTYPE*)(IUnknown*, const SamplerDesc2*, D3D12_CPU_DESCRIPTOR_HANDLE);

constexpr size_t kMaxSamplerSlots = size_t(1) << 17;
constexpr uint32_t kSamplerLoggedFull = 1u << 24;
struct SamplerSlot
{
    SamplerDesc2 desc{};
    bool v2 = false;           // written with CreateSampler2
    int32_t carried = 0;       // the bias the descriptor carries, in hundredths
};
struct SamplerSlots
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<SIZE_T, SamplerSlot> slots;
    // DescribeMipBias: samplers made per verdict, of them made with a bias, copies seen and written again, the table full.
    uint64_t verdicts[size_t(mip_bias::Verdict::eCount)]{};
    uint64_t madeBiased = 0, copies = 0, full = 0;
    std::atomic<uint64_t> rewritten{0};
    std::atomic<uint32_t> logged{0};
};
SamplerSlots* gSamplerSlots = nullptr;         // made before the hooks are placed, never freed
std::atomic<int32_t> gMipBiasCenti{0};         // the bias in force, in hundredths of a mip level
std::atomic<bool> gSamplerHooks{false};        // CreateSampler hooked, and CreateSampler2 where the runtime has it
std::atomic<UINT> gSamplerIncrement{0};        // the sampler descriptor size

SamplerDesc2 Desc2Of(const D3D12_SAMPLER_DESC& desc) noexcept
{
    SamplerDesc2 out{};
    out.Filter = desc.Filter;
    out.AddressU = desc.AddressU;
    out.AddressV = desc.AddressV;
    out.AddressW = desc.AddressW;
    out.MipLODBias = desc.MipLODBias;
    out.MaxAnisotropy = desc.MaxAnisotropy;
    out.ComparisonFunc = desc.ComparisonFunc;
    std::memcpy(out.BorderColor, desc.BorderColor, sizeof(out.BorderColor));
    out.MinLOD = desc.MinLOD;
    out.MaxLOD = desc.MaxLOD;
    out.Flags = 0;
    return out;
}

D3D12_SAMPLER_DESC Desc1Of(const SamplerDesc2& desc) noexcept
{
    D3D12_SAMPLER_DESC out{};
    out.Filter = desc.Filter;
    out.AddressU = desc.AddressU;
    out.AddressV = desc.AddressV;
    out.AddressW = desc.AddressW;
    out.MipLODBias = desc.MipLODBias;
    out.MaxAnisotropy = desc.MaxAnisotropy;
    out.ComparisonFunc = desc.ComparisonFunc;
    std::memcpy(out.BorderColor, desc.BorderColor, sizeof(out.BorderColor));
    out.MinLOD = desc.MinLOD;
    out.MaxLOD = desc.MaxLOD;
    return out;
}

mip_bias::Sampler ShapeOf(const SamplerDesc2& desc, bool v2) noexcept
{
    mip_bias::Sampler shape;
    shape.filter = uint32_t(desc.Filter);
    shape.addressU = uint32_t(desc.AddressU);
    shape.addressV = uint32_t(desc.AddressV);
    shape.addressW = uint32_t(desc.AddressW);
    shape.flags = v2 ? desc.Flags : 0u;
    shape.mipLodBias = desc.MipLODBias;
    shape.minLod = desc.MinLOD;
    shape.maxLod = desc.MaxLOD;
    return shape;
}

// The game writes a sampler at `handle`: the bias it is made with (0: as the game gave it). `ours`: a write of the
// feed's own, which only takes the entry out.
int32_t SamplerMade(const SamplerDesc2& desc, bool v2, SIZE_T handle, bool ours) noexcept
try
{
    SamplerSlots* const table = gSamplerSlots;
    if (!table || !handle || !gSamplerHooks.load(std::memory_order_acquire)) return 0;
    const mip_bias::Verdict verdict = mip_bias::Classify(ShapeOf(desc, v2));
    const int32_t centi = !ours && verdict == mip_bias::Verdict::eBias ? gMipBiasCenti.load(std::memory_order_acquire) : 0;
    bool full = false;
    {
        SrwExclusive guard(table->lock);
        if (ours || verdict != mip_bias::Verdict::eBias) table->slots.erase(handle);
        else {
            SamplerSlot slot;
            slot.desc = desc;
            slot.v2 = v2;
            slot.carried = centi;
            const auto found = table->slots.find(handle);
            if (found != table->slots.end()) found->second = slot;
            else if (table->slots.size() < kMaxSamplerSlots) table->slots.emplace(handle, slot);
            else full = true;
        }
        if (!ours) {
            ++table->verdicts[size_t(verdict)];
            if (centi) ++table->madeBiased;
            if (full) ++table->full;
        }
    }
    // What was biased and why, once per kind.
    const uint32_t bit = full ? kSamplerLoggedFull : 1u << uint32_t(verdict);
    if (!ours && !(table->logged.fetch_or(bit, std::memory_order_relaxed) & bit)) {
        char bias[16]{};
        mip_bias::CentiText(centi, bias, sizeof(bias));
        LogLine(L"mip bias: %hs: filter 0x%X address %u/%u/%u lod %.3g..%.3g bias %.2f flags 0x%X (%hs; bias in force %hs)",
            full ? "a material's sampler made, not kept (too many)" : verdict == mip_bias::Verdict::eBias
                ? "a material's sampler made, takes the bias" : "a sampler made, left as it is",
            unsigned(desc.Filter), unsigned(desc.AddressU), unsigned(desc.AddressV), unsigned(desc.AddressW), double(desc.MinLOD),
            double(desc.MaxLOD), double(desc.MipLODBias), v2 ? desc.Flags : 0u, mip_bias::VerdictName(verdict), bias);
    }
    return centi;
}
catch (...)
{
    return 0;
}

// Our write of a sampler the game made, at `centi` (0: its own bias back), on the copy's destination.
void WriteSampler(ID3D12Device* device, const SamplerSlot& slot, SIZE_T handle, int32_t centi) noexcept
{
    SamplerDesc2 desc = slot.desc;
    desc.MipLODBias = centi ? mip_bias::Biased(slot.desc.MipLODBias, centi) : slot.desc.MipLODBias;
    const D3D12_CPU_DESCRIPTOR_HANDLE destination{handle};
    if (slot.v2) {
        const auto create2 = Original<CreateSampler2Fn, 3, kCreateSampler2>();
        ComPtr<IUnknown> device11;
        if (create2 && SUCCEEDED(device->QueryInterface(kDevice11Guid, reinterpret_cast<void**>(device11.GetAddressOf()))) && device11)
            create2(device11.Get(), &desc, destination);
        return;
    }
    const D3D12_SAMPLER_DESC desc1 = Desc1Of(desc);
    Original<CreateSamplerFn, 3, kCreateSampler>()(device, &desc1, destination);
}

// After the game's copy of sampler descriptors: each copied from a handle it made a material's sampler at, whose bias
// is not the one in force, is written again at the destination; every destination's entry goes.
void SamplersCopied(ID3D12Device* device, UINT destinationRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destinationStarts,
    const UINT* destinationSizes, UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts, const UINT* sourceSizes) noexcept
try
{
    SamplerSlots* const table = gSamplerSlots;
    if (!table || !device || !destinationStarts || !sourceStarts || !gSamplerHooks.load(std::memory_order_acquire)) return;
    UINT increment = gSamplerIncrement.load(std::memory_order_relaxed);
    if (!increment) {
        increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        gSamplerIncrement.store(increment, std::memory_order_relaxed);
    }
    if (!increment) return;
    const int32_t centi = gMipBiasCenti.load(std::memory_order_acquire);
    struct Rewrite
    {
        SIZE_T handle;
        SamplerSlot slot;
    };
    Rewrite rewrites[32];
    UINT destination = 0, source = 0, destinationOffset = 0, sourceOffset = 0;
    uint32_t step = 0;
    bool done = false;
    while (!done) {
        size_t pending = 0;
        {
            SrwExclusive guard(table->lock);
            while (pending < std::size(rewrites)) {
                if (step++ >= kMaxDescriptorsCopied || destination >= destinationRanges || source >= sourceRanges) {
                    done = true;
                    break;
                }
                const UINT destinationSize = destinationSizes ? destinationSizes[destination] : 1;
                const UINT sourceSize = sourceSizes ? sourceSizes[source] : 1;
                if (destinationOffset >= destinationSize) { ++destination; destinationOffset = 0; continue; }
                if (sourceOffset >= sourceSize) { ++source; sourceOffset = 0; continue; }
                const SIZE_T to = destinationStarts[destination].ptr + SIZE_T(destinationOffset) * increment;
                const SIZE_T from = sourceStarts[source].ptr + SIZE_T(sourceOffset) * increment;
                ++destinationOffset;
                ++sourceOffset;
                ++table->copies;
                const auto found = table->slots.find(from);
                if (found != table->slots.end() && found->second.carried != centi) rewrites[pending++] = Rewrite{to, found->second};
                if (to != from) table->slots.erase(to);
            }
        }
        for (size_t index = 0; index < pending; ++index) WriteSampler(device, rewrites[index].slot, rewrites[index].handle, centi);
        if (pending) table->rewritten.fetch_add(pending, std::memory_order_relaxed);
    }
}
catch (...) {}

void STDMETHODCALLTYPE HookCreateSampler(ID3D12Device* device, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    const int32_t centi = desc ? SamplerMade(Desc2Of(*desc), false, handle.ptr, tInside != 0) : 0;
    if (!centi) {
        Original<CreateSamplerFn, 3, kCreateSampler>()(device, desc, handle);
        return;
    }
    D3D12_SAMPLER_DESC biased = *desc;
    biased.MipLODBias = mip_bias::Biased(desc->MipLODBias, centi);
    Original<CreateSamplerFn, 3, kCreateSampler>()(device, &biased, handle);
}
void STDMETHODCALLTYPE HookCreateSampler2(IUnknown* device, const SamplerDesc2* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    const int32_t centi = desc ? SamplerMade(*desc, true, handle.ptr, tInside != 0) : 0;
    if (!centi) {
        Original<CreateSampler2Fn, 3, kCreateSampler2>()(device, desc, handle);
        return;
    }
    SamplerDesc2 biased = *desc;
    biased.MipLODBias = mip_bias::Biased(desc->MipLODBias, centi);
    Original<CreateSampler2Fn, 3, kCreateSampler2>()(device, &biased, handle);
}

void STDMETHODCALLTYPE HookCopyDescriptors(ID3D12Device* device, UINT destinationRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destinationStarts, const UINT* destinationSizes,
    UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts, const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    Original<CopyDescriptorsFn, 2, kCopyDescriptors>()(device, destinationRanges, destinationStarts, destinationSizes, sourceRanges, sourceStarts, sourceSizes, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && !tInside)
        SamplersCopied(device, destinationRanges, destinationStarts, destinationSizes, sourceRanges, sourceStarts, sourceSizes);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        OnCopyDescriptors(destinationRanges, destinationStarts, destinationSizes, sourceRanges, sourceStarts, sourceSizes, device->GetDescriptorHandleIncrementSize(type));
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        OnCopyBindings(destinationRanges, destinationStarts, destinationSizes, sourceRanges, sourceStarts, sourceSizes,
            type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? gRtvIncrement.load(std::memory_order_relaxed) : gViewIncrement.load(std::memory_order_relaxed));
}
void STDMETHODCALLTYPE HookCopyDescriptorsSimple(ID3D12Device* device, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    Original<CopyDescriptorsSimpleFn, 2, kCopyDescriptorsSimple>()(device, count, destination, source, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && !tInside)
        SamplersCopied(device, 1, &destination, &count, 1, &source, &count);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
    {
        const UINT increment = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? gRtvIncrement.load(std::memory_order_relaxed)
            : gViewIncrement.load(std::memory_order_relaxed);
        for (UINT index = 0; index < count && index < kMaxDescriptorsCopied; ++index)
            CopyBinding(destination.ptr + SIZE_T(index) * increment, source.ptr + SIZE_T(index) * increment, increment);
    }
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
    const UINT increment = device->GetDescriptorHandleIncrementSize(type);
    for (UINT index = 0; index < count && index < kMaxDescriptorsCopied; ++index)
        CopyOneView(destination.ptr + SIZE_T(index) * increment, source.ptr + SIZE_T(index) * increment);
}
void STDMETHODCALLTYPE HookExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    Submitted submitted;
    if (Active()) OnSubmit(queue, count, lists, submitted);
    Original<ExecuteCommandListsFn, 2, kExecuteCommandLists>()(queue, count, lists);
    if (submitted.ticket.value && Active()) try {
        Core& core = *gCore;
        std::lock_guard lock(core.mutex);
        if (core.attached && submitted.epoch == gEpoch.load(std::memory_order_acquire))
            core.ordering.Complete(submitted.ticket);
    } catch (...) {}
}

std::atomic<bool> gObserveTimelines{false};

using QueueSyncFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
using CpuSignalFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Fence*, UINT64);

// A fence that says nothing about the queues' order from now on, and why.
void NoteFenceLocked(Core& core, uint32_t f, uint32_t q, uint64_t value, uint64_t completed)
{
    if (core.fenceNotes >= 8) return;
    ++core.fenceNotes;
    LogLine(L"fence %u of %u says nothing about the queues' order from now on: %hs (queue %d, value %llu, it read %llu)", f, KnownFences(core),
        order::RefusalName(core.ordering.Why(f)), int(q), static_cast<unsigned long long>(value), static_cast<unsigned long long>(completed));
}

// The fence is held while it supplies ordering evidence. No wait or signal is
// introduced by the observer, and driver calls run outside the observation lock.
template<bool Signal>
HRESULT STDMETHODCALLTYPE HookQueueSync(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value)
{
    constexpr int method = Signal ? kSignalQueue : kWaitQueue;
    const auto original = Original<QueueSyncFn, 6, method>();
    if (!Active() || !gObserveTimelines.load(std::memory_order_acquire) || !fence) return original(queue, fence, value);
    InsideScope inside;
    uint32_t q = order::kInvalid, f = order::kInvalid;
    uint64_t completed = UINT64_MAX;
    order::Order::Point before;
    const uint64_t epoch = gEpoch.load(std::memory_order_acquire);
    try {
        ComPtr<ID3D12Device> device;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))) && device && device.Get() == gDevice.load(std::memory_order_acquire)) {
            ComPtr<ID3D12Fence1> local;
            if (SUCCEEDED(fence->QueryInterface(IID_PPV_ARGS(&local))) && local
                && !(local->GetCreationFlags() & D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER)) {
                // One made to be shared counts too: a value nobody was seen to signal refuses it (Refusal::eElsewhere).
                if constexpr (Signal) completed = fence->GetCompletedValue();
                Core& core = *gCore;
                std::lock_guard lock(core.mutex);
                if (core.attached && epoch == gEpoch.load(std::memory_order_acquire) && core.fence.Get() != fence) {
                    q = Identity(core.queues, queue, true);
                    f = Identity(core.timelines, fence, Signal);
                    if constexpr (Signal) before = core.ordering.Here(q);
                }
            }
        }
    } catch (...) { f = order::kInvalid; }
    const HRESULT result = original(queue, fence, value);
    if (SUCCEEDED(result) && f != order::kInvalid) try {
        Core& core = *gCore;
        std::lock_guard lock(core.mutex);
        if (core.attached && epoch == gEpoch.load(std::memory_order_acquire)) {
            if constexpr (Signal) {
                const bool counted = core.ordering.Why(f) == order::Refusal::eNone;
                if (!core.ordering.Signal(f, value, before, completed) && counted) NoteFenceLocked(core, f, q, value, completed);
            }
            // V1.8.1: a wait may go in before the signal it waits for.
            else if (!core.ordering.Wait(q, f, value))
                core.ordering.Await(q, f, value);
        }
    } catch (...) {}
    return result;
}

HRESULT STDMETHODCALLTYPE HookCpuSignal(ID3D12Fence* fence, UINT64 value)
{
    if (Active() && gObserveTimelines.load(std::memory_order_acquire)) try {
        InsideScope inside;
        Core& core = *gCore;
        const uint64_t completed = fence->GetCompletedValue();
        std::lock_guard lock(core.mutex);
        if (core.attached) {
            const uint32_t f = Identity(core.timelines, fence, false);
            const bool counted = f != order::kInvalid && core.ordering.Why(f) == order::Refusal::eNone;
            core.ordering.Reject(f);
            if (counted) NoteFenceLocked(core, f, order::kInvalid, value, completed);
        }
    } catch (...) {}
    return Original<CpuSignalFn, 7, kCpuFence>()(fence, value);
}

// ---- the game's anti-aliasing pass (d3d12taa.1) ----
// A dispatch while the feed watches the game's passes: judged, and taken or left out where it is the frame's
// anti-aliasing pass.
template<int W> void STDMETHODCALLTYPE HookDispatch(List* list, UINT x, UINT y, UINT z)
{
    if (Active() && Watching())
    {
        Recorder recorder;
        recorder.record = &RecordDispatch;
        recorder.original = gTrampoline<W, kDispatch>;
        recorder.list = list;
        recorder.a = x;
        recorder.b = y;
        recorder.c = z;
        if (OnPass(list, true, x, y, recorder)) return;
    }
    Original<DispatchFn, W, kDispatch>()(list, x, y, z);
}
// A copy writes its destination too: a history the game copies its output into is drawn into by that frame.
void DisplayWrite(ListState& state, ID3D12Resource* to, bool whole) noexcept
{
    if (!IsOutput(to)) return;
    state.outputTouched = true;
    if (whole && !state.predicated) state.overlay.Scene(reinterpret_cast<uintptr_t>(to));
    else state.overlay.Clear();
}

void NoteTransferAccess(List* list, ID3D12Resource* to, ID3D12Resource* from,
    UINT destination = UINT32_MAX, UINT source = UINT32_MAX) noexcept
{
    if (!Active() || ((!to || !Interesting(to)) && (!from || !Interesting(from)))) return;
    if (ListState* state = OpenList(list)) try {
        Flush(*state);
        if (from && Interesting(from)) Push(*state, EventKind::eAccess, 0, Subject(from), source);
        if (to && Interesting(to)) Push(*state, EventKind::eGone, 0, Subject(to), destination);
    } catch (...) { state->overflowed = true; }
}

template<int W> void STDMETHODCALLTYPE HookCopyTextureRegion(List* list, const D3D12_TEXTURE_COPY_LOCATION* destination, UINT x, UINT y, UINT z,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* box)
{
    const auto base = [](const D3D12_TEXTURE_COPY_LOCATION* item) {
        return item && item->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
            ? item->pResource : nullptr;
    };
    NoteTransferAccess(list, base(destination), base(source), base(destination) ? destination->SubresourceIndex : UINT32_MAX,
        base(source) ? source->SubresourceIndex : UINT32_MAX);
    if (Active() && Watching() && base(destination)) {
        const auto to = GraphId(destination->pResource,destination->SubresourceIndex);
        NoteWritten(to);
        if (ListState* state = OpenList(list)) {
            const bool whole = !x && !y && !z && !box && base(source);
            if (!destination->SubresourceIndex) DisplayWrite(*state,destination->pResource,whole);
            state->trace.Transfer(to, whole ? GraphId(source->pResource,source->SubresourceIndex) : 0);
        }
    }
    Original<CopyTextureRegionFn, W, kCopyTextureRegion>()(list, destination, x, y, z, source, box);
}
template<int W> void STDMETHODCALLTYPE HookCopyResource(List* list, ID3D12Resource* destination, ID3D12Resource* source)
{
    NoteTransferAccess(list, destination, source);
    if (Active() && Watching()) {
        NoteWritten(GraphId(destination,0));
        if (ListState* state = OpenList(list)) {
            DisplayWrite(*state,destination,true);
            state->trace.Transfer(reinterpret_cast<uintptr_t>(destination), reinterpret_cast<uintptr_t>(source));
        }
    }
    Original<CopyResourceFn, W, kCopyResource>()(list, destination, source);
}
template<int W> void STDMETHODCALLTYPE HookResolveSubresource(List* list, ID3D12Resource* dst, UINT index,
    ID3D12Resource* src, UINT from, DXGI_FORMAT format)
{
    NoteTransferAccess(list, dst, src, index, from);
    if (Active() && Watching()) {
        NoteWritten(GraphId(dst,index));
        if (ListState* state = OpenList(list)) {
            if (!index) DisplayWrite(*state,dst,true);
            state->trace.Transfer(GraphId(dst,index), GraphId(src,from), graph::Kind::Resolve);
        }
    }
    using ResolveFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
    Original<ResolveFn, W, kResolveSubresource>()(list, dst, index, src, from, format);
}
template<int W> void STDMETHODCALLTYPE HookSetPipelineState(List* list, ID3D12PipelineState* pipeline)
{
    if (Active()) OnSetPipeline(list, pipeline);
    Original<SetPipelineFn, W, kSetPipelineState>()(list, pipeline);
}
template<int W> void STDMETHODCALLTYPE HookSetDescriptorHeaps(List* list, UINT count, ID3D12DescriptorHeap* const* heaps)
{
    if (Active()) OnSetHeaps(list, count, heaps);
    Original<SetHeapsFn, W, kSetDescriptorHeaps>()(list, count, heaps);
}
template<int W, int Index, bool Compute> void STDMETHODCALLTYPE HookRootSignature(List* list, ID3D12RootSignature* signature)
{
    if (Active()) OnSetRootSignature(list, Compute, signature);
    Original<SetRootSignatureFn, W, Index>()(list, signature);
}
template<int W, int Index, bool Compute> void STDMETHODCALLTYPE HookRootTable(List* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    if (Active()) OnSetRootValue(list, Compute, index, handle.ptr);
    Original<SetRootTableFn, W, Index>()(list, index, handle);
}
template<int W, int Index, bool Compute> void STDMETHODCALLTYPE HookRootConstant(List* list, UINT index, UINT value, UINT offset)
{
    if (Active()) OnSetRootConstants(list, Compute, index, 1, &value, offset);
    Original<SetRootConstantFn, W, Index>()(list, index, value, offset);
}
template<int W, int Index, bool Compute> void STDMETHODCALLTYPE HookRootConstants(List* list, UINT index, UINT count, const void* data, UINT offset)
{
    if (Active()) OnSetRootConstants(list, Compute, index, count, data, offset);
    Original<SetRootConstantsFn, W, Index>()(list, index, count, data, offset);
}
template<int W, int Index, bool Compute> void STDMETHODCALLTYPE HookRootAddress(List* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    if (Active()) OnSetRootValue(list, Compute, index, address);
    Original<SetRootAddressFn, W, Index>()(list, index, address);
}

// The device's: always on, like the view hooks above.
HRESULT STDMETHODCALLTYPE HookCreateGraphicsPipeline(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pipeline)
{
    const HRESULT result = Original<CreateGraphicsPipelineFn, 3, kCreateGraphicsPipelineState>()(device, desc, riid, pipeline);
    if (SUCCEEDED(result) && desc && pipeline && *pipeline) OnPipelineMade(*pipeline, desc->PS, false, desc);
    return result;
}
HRESULT STDMETHODCALLTYPE HookCreateComputePipeline(ID3D12Device* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pipeline)
{
    const HRESULT result = Original<CreateComputePipelineFn, 3, kCreateComputePipelineState>()(device, desc, riid, pipeline);
    if (SUCCEEDED(result) && desc && pipeline && *pipeline) OnPipelineMade(*pipeline, desc->CS, true);
    return result;
}
// A stream or a pipeline library bypasses both legacy creation calls. A cache hit
// still supplies the matching description. Never inspect an unsuccessful lookup.
void OnStreamMade(void* pipeline, const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept
{
    D3D12_SHADER_BYTECODE shader{};
    bool compute = false;
    // An unreadable description withdraws any old entry for a recycled address.
    d3d12_bindings::StreamShader(desc, shader, compute);
    OnPipelineMade(pipeline, shader, compute);
}

HRESULT STDMETHODCALLTYPE HookCreatePipelineState(ID3D12Device2* device, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid, void** out)
{
    const HRESULT result = Original<decltype(&HookCreatePipelineState), 3, kCreatePipelineState>()(device, desc, iid, out);
    if (SUCCEEDED(result) && desc && out && *out) OnStreamMade(*out, *desc);
    return result;
}

HRESULT STDMETHODCALLTYPE HookLoadGraphics(ID3D12PipelineLibrary* library, LPCWSTR name,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out)
{
    const HRESULT result = Original<decltype(&HookLoadGraphics), 5, kLoadGraphics>()(library, name, desc, iid, out);
    if (SUCCEEDED(result) && desc && out && *out) OnPipelineMade(*out, desc->PS, false, desc);
    return result;
}

HRESULT STDMETHODCALLTYPE HookLoadCompute(ID3D12PipelineLibrary* library, LPCWSTR name,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out)
{
    const HRESULT result = Original<decltype(&HookLoadCompute), 5, kLoadCompute>()(library, name, desc, iid, out);
    if (SUCCEEDED(result) && desc && out && *out) OnPipelineMade(*out, desc->CS, true);
    return result;
}

HRESULT STDMETHODCALLTYPE HookLoadStream(ID3D12PipelineLibrary1* library, LPCWSTR name,
    const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid, void** out)
{
    const HRESULT result = Original<decltype(&HookLoadStream), 5, kLoadStream>()(library, name, desc, iid, out);
    if (SUCCEEDED(result) && desc && out && *out) OnStreamMade(*out, *desc);
    return result;
}

HRESULT STDMETHODCALLTYPE HookCreateRootSignature(ID3D12Device* device, UINT nodeMask, const void* blob, SIZE_T size, REFIID riid, void** signature)
{
    const HRESULT result = Original<CreateRootSignatureFn, 3, kCreateRootSignature>()(device, nodeMask, blob, size, riid, signature);
    if (SUCCEEDED(result) && signature && *signature) OnRootSignatureMade(*signature, blob, size);
    return result;
}
// gamecam.1: a buffer of the game's mapped, and its last Unmap (OnMapped, OnUnmapping). Ours, made inside a scope of
// ours, are none of it. ID3D12Resource's own: index 8 Map, 9 Unmap.
using ResourceMapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);
using ResourceUnmapFn = void(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*);
constexpr int kResourceMap = 8, kResourceUnmap = 9;
HRESULT STDMETHODCALLTYPE HookResourceMap(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* range, void** data)
{
    const HRESULT result = Original<ResourceMapFn, 4, kResourceMap>()(resource, subresource, range, data);
    if (SUCCEEDED(result) && subresource == 0 && data && *data && !tInside) OnMapped(resource, *data);
    return result;
}
void STDMETHODCALLTYPE HookResourceUnmap(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* range)
{
    if (subresource == 0 && !tInside) OnUnmapping(resource);
    Original<ResourceUnmapFn, 4, kResourceUnmap>()(resource, subresource, range);
}

// Where a new resource is (V1.8.1). Its size is asked of the device the game made it on, as the game had to.
void NotePlaced(ID3D12Device* device, HRESULT result, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc, void** made) noexcept
{
    if (FAILED(result) || !device || !heap || !desc || !made || !*made) return;
    const D3D12_RESOURCE_ALLOCATION_INFO size = device->GetResourceAllocationInfo(0, 1, desc);
    if (!size.SizeInBytes || size.SizeInBytes == UINT64_MAX) return;
    KeepPlacement(*made, order::Placement{heap, offset, size.SizeInBytes});
}
D3D12_RESOURCE_DESC Desc0Of(const D3D12_RESOURCE_DESC1& desc) noexcept
{
    D3D12_RESOURCE_DESC out{};
    out.Dimension = desc.Dimension;
    out.Alignment = desc.Alignment;
    out.Width = desc.Width;
    out.Height = desc.Height;
    out.DepthOrArraySize = desc.DepthOrArraySize;
    out.MipLevels = desc.MipLevels;
    out.Format = desc.Format;
    out.SampleDesc = desc.SampleDesc;
    out.Layout = desc.Layout;
    out.Flags = desc.Flags;
    return out;
}
// A committed target: its memory is its own. The others are never asked about.
void NoteCommitted(HRESULT result, D3D12_RESOURCE_FLAGS flags, void** made) noexcept
{
    if (SUCCEEDED(result) && made && *made
        && (UINT(flags) & UINT(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
        KeepPlacement(*made, order::Placement{nullptr, 0, 0, true});
}
HRESULT STDMETHODCALLTYPE HookCreateCommitted1(ID3D12Device4* device, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, ID3D12ProtectedResourceSession* session,
    REFIID riid, void** made)
{
    const HRESULT result = Original<CreateCommitted1Fn, 3, kCreateCommittedResource1>()(device, heap, heapFlags, desc, state, clear, session, riid, made);
    if (desc) NoteCommitted(result, desc->Flags, made);
    return result;
}
HRESULT STDMETHODCALLTYPE HookCreateCommitted2(ID3D12Device8* device, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, ID3D12ProtectedResourceSession* session,
    REFIID riid, void** made)
{
    const HRESULT result = Original<CreateCommitted2Fn, 3, kCreateCommittedResource2>()(device, heap, heapFlags, desc, state, clear, session, riid, made);
    if (desc) NoteCommitted(result, desc->Flags, made);
    return result;
}
HRESULT STDMETHODCALLTYPE HookCreateCommitted3(ID3D12Device10* device, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* clear, ID3D12ProtectedResourceSession* session,
    UINT32 castable, const DXGI_FORMAT* formats, REFIID riid, void** made)
{
    const HRESULT result = Original<CreateCommitted3Fn, 3, kCreateCommittedResource3>()(device, heap, heapFlags, desc, layout, clear, session,
        castable, formats, riid, made);
    if (desc) NoteCommitted(result, desc->Flags, made);
    return result;
}
HRESULT STDMETHODCALLTYPE HookCreateCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** made)
{
    const HRESULT result = Original<CreateCommittedFn, 3, kCreateCommittedResource>()(device, heap, heapFlags, desc, state, clear, riid, made);
    if (desc) NoteCommitted(result, desc->Flags, made);
    return result;
}
HRESULT STDMETHODCALLTYPE HookCreatePlaced(ID3D12Device* device, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** made)
{
    const HRESULT result = Original<CreatePlacedFn, 3, kCreatePlacedResource>()(device, heap, offset, desc, state, clear, riid, made);
    NotePlaced(device, result, heap, offset, desc, made);
    return result;
}
HRESULT STDMETHODCALLTYPE HookCreatePlaced1(ID3D12Device8* device, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC1* desc,
    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** made)
{
    const HRESULT result = Original<CreatePlaced1Fn, 3, kCreatePlacedResource1>()(device, heap, offset, desc, state, clear, riid, made);
    if (SUCCEEDED(result) && desc) {
        const D3D12_RESOURCE_DESC plain = Desc0Of(*desc);
        NotePlaced(device, result, heap, offset, &plain, made);
    }
    return result;
}
HRESULT STDMETHODCALLTYPE HookCreatePlaced2(ID3D12Device10* device, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC1* desc,
    D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* clear, UINT32 castable, const DXGI_FORMAT* formats, REFIID riid, void** made)
{
    const HRESULT result = Original<CreatePlaced2Fn, 3, kCreatePlacedResource2>()(device, heap, offset, desc, layout, clear, castable, formats,
        riid, made);
    if (SUCCEEDED(result) && desc) {
        const D3D12_RESOURCE_DESC plain = Desc0Of(*desc);
        NotePlaced(device, result, heap, offset, &plain, made);
    }
    return result;
}

void STDMETHODCALLTYPE HookCreateCbv(ID3D12Device* device, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    Original<CreateCbvFn, 3, kCreateConstantBufferView>()(device, desc, handle);
    OnConstantView(desc, handle.ptr);
}
void STDMETHODCALLTYPE HookCreateSrv(ID3D12Device* device, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    Original<CreateSrvFn, 3, kCreateShaderResourceView>()(device, resource, desc, handle);
    OnReadView(resource, desc, handle.ptr);
}
void STDMETHODCALLTYPE HookCreateUav(ID3D12Device* device, ID3D12Resource* resource, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    Original<CreateUavFn, 3, kCreateUnorderedAccessView>()(device, resource, counter, desc, handle);
    OnWriteView(resource, desc, handle.ptr);
}

// ---- D3D12CreateDevice, for a game whose device no gateway sees (WatchDeviceCreation) ----
using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
std::atomic<CreateDeviceFn> gCreateDevice{nullptr};

HRESULT WINAPI HookCreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** device)
{
    const CreateDeviceFn original = gCreateDevice.load(std::memory_order_acquire);
    if (!original) return E_UNEXPECTED;   // never published before its trampoline
    const HRESULT result = original(adapter, level, riid, device);
    const DWORD error = GetLastError();
    if (SUCCEEDED(result) && device && *device && !tInside) OnDevice(static_cast<IUnknown*>(*device));
    SetLastError(error);
    return result;
}

struct HookEntry { int index; void* detour; void** trampoline; };

template<int W, int Index, class Detour> HookEntry Entry(Detour detour) noexcept
{
    return HookEntry{Index, reinterpret_cast<void*>(detour), &gTrampoline<W, Index>};
}

template<int W> std::array<HookEntry, 9> DirectEntries() noexcept
{
    return {{
        Entry<W, kClose>(&HookClose<W>), Entry<W, kReset>(&HookReset<W>), Entry<W, kDrawInstanced>(&HookDrawInstanced<W>),
        Entry<W, kDrawIndexedInstanced>(&HookDrawIndexedInstanced<W>), Entry<W, kResourceBarrier>(&HookResourceBarrier<W>),
        Entry<W, kExecuteBundle>(&HookExecuteBundle<W>), Entry<W, kOMSetRenderTargets>(&HookOMSetRenderTargets<W>),
        Entry<W, kClearDepthStencilView>(&HookClearDepthStencilView<W>), Entry<W, kExecuteIndirect>(&HookExecuteIndirect<W>),
    }};
}

// Only what a compute list can legally call and the observer needs: the rest of its table may be shared error stubs.
template<int W> std::array<HookEntry, 3> ComputeEntries() noexcept
{
    return {{Entry<W, kClose>(&HookClose<W>), Entry<W, kReset>(&HookReset<W>), Entry<W, kResourceBarrier>(&HookResourceBarrier<W>)}};
}

template<int W> std::array<HookEntry, 2> RenderPassEntries() noexcept
{
    return {{Entry<W, kBeginRenderPass>(&HookBeginRenderPass<W>), Entry<W, kEndRenderPass>(&HookEndRenderPass<W>)}};
}

template<int W> std::array<HookEntry, 1> EnhancedBarrierEntries() noexcept
{
    return {{Entry<W, kBarrier>(&HookEnhancedBarrier<W>)}};
}

// The game's anti-aliasing pass (d3d12taa.1): what a direct list's passes run with, and the passes themselves.
template<int W> std::array<HookEntry, 22> TaaDirectEntries() noexcept
{
    return {{
        Entry<W, kSetPredication>(&HookSetPredication<W>),
        Entry<W, kClearRenderTargetView>(&HookClearRenderTargetView<W>),
        Entry<W, kResolveSubresource>(&HookResolveSubresource<W>),
        Entry<W, kDispatch>(&HookDispatch<W>), Entry<W, kCopyTextureRegion>(&HookCopyTextureRegion<W>),
        Entry<W, kCopyResource>(&HookCopyResource<W>), Entry<W, kSetPipelineState>(&HookSetPipelineState<W>),
        Entry<W, kSetDescriptorHeaps>(&HookSetDescriptorHeaps<W>),
        Entry<W, kSetComputeRootSignature>(&HookRootSignature<W, kSetComputeRootSignature, true>),
        Entry<W, kSetGraphicsRootSignature>(&HookRootSignature<W, kSetGraphicsRootSignature, false>),
        Entry<W, kSetComputeRootDescriptorTable>(&HookRootTable<W, kSetComputeRootDescriptorTable, true>),
        Entry<W, kSetGraphicsRootDescriptorTable>(&HookRootTable<W, kSetGraphicsRootDescriptorTable, false>),
        Entry<W, kSetComputeRoot32BitConstant>(&HookRootConstant<W, kSetComputeRoot32BitConstant, true>),
        Entry<W, kSetGraphicsRoot32BitConstant>(&HookRootConstant<W, kSetGraphicsRoot32BitConstant, false>),
        Entry<W, kSetComputeRoot32BitConstants>(&HookRootConstants<W, kSetComputeRoot32BitConstants, true>),
        Entry<W, kSetGraphicsRoot32BitConstants>(&HookRootConstants<W, kSetGraphicsRoot32BitConstants, false>),
        Entry<W, kSetComputeRootConstantBufferView>(&HookRootAddress<W, kSetComputeRootConstantBufferView, true>),
        Entry<W, kSetGraphicsRootConstantBufferView>(&HookRootAddress<W, kSetGraphicsRootConstantBufferView, false>),
        Entry<W, kSetComputeRootShaderResourceView>(&HookRootAddress<W, kSetComputeRootShaderResourceView, true>),
        Entry<W, kSetGraphicsRootShaderResourceView>(&HookRootAddress<W, kSetGraphicsRootShaderResourceView, false>),
        Entry<W, kSetComputeRootUnorderedAccessView>(&HookRootAddress<W, kSetComputeRootUnorderedAccessView, true>),
        Entry<W, kSetGraphicsRootUnorderedAccessView>(&HookRootAddress<W, kSetGraphicsRootUnorderedAccessView, false>),
    }};
}

// Only what a compute list can legally call, as ComputeEntries.
template<int W> std::array<HookEntry, 12> TaaComputeEntries() noexcept
{
    return {{
        Entry<W, kDispatch>(&HookDispatch<W>), Entry<W, kCopyTextureRegion>(&HookCopyTextureRegion<W>),
        Entry<W, kCopyResource>(&HookCopyResource<W>), Entry<W, kSetPipelineState>(&HookSetPipelineState<W>),
        Entry<W, kSetDescriptorHeaps>(&HookSetDescriptorHeaps<W>),
        Entry<W, kSetComputeRootSignature>(&HookRootSignature<W, kSetComputeRootSignature, true>),
        Entry<W, kSetComputeRootDescriptorTable>(&HookRootTable<W, kSetComputeRootDescriptorTable, true>),
        Entry<W, kSetComputeRoot32BitConstant>(&HookRootConstant<W, kSetComputeRoot32BitConstant, true>),
        Entry<W, kSetComputeRoot32BitConstants>(&HookRootConstants<W, kSetComputeRoot32BitConstants, true>),
        Entry<W, kSetComputeRootConstantBufferView>(&HookRootAddress<W, kSetComputeRootConstantBufferView, true>),
        Entry<W, kSetComputeRootShaderResourceView>(&HookRootAddress<W, kSetComputeRootShaderResourceView, true>),
        Entry<W, kSetComputeRootUnorderedAccessView>(&HookRootAddress<W, kSetComputeRootUnorderedAccessView, true>),
    }};
}

// Each of a group's methods on a body of its own: a shared one would make one detour tell two methods apart.
template<size_t N> bool Distinct(void** table, const std::array<HookEntry, N>& entries) noexcept
{
    for (size_t one = 0; one < N; ++one)
        for (size_t other = one + 1; other < N; ++other)
            if (table[entries[one].index] == table[entries[other].index]) return false;
    return true;
}

// Code in a loaded image (the runtime), pinned for the process before it is hooked.
bool Pinned(void* target) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    HMODULE image = nullptr;
    return target && VirtualQuery(target, &memory, sizeof(memory)) == sizeof(memory) && memory.Type == MEM_IMAGE && memory.AllocationBase
        && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, static_cast<LPCWSTR>(target), &image)
        && image == static_cast<HMODULE>(memory.AllocationBase);
}

bool AddHook(std::vector<void*>& created, void* target, void* detour, void** trampoline, const wchar_t* table, int index)
{
    // One body, one detour. Slots of one table share a body only when they have the same signature, and both tables'
    // lists reach the first detour with the right trampoline.
    if (std::find(created.begin(), created.end(), target) != created.end()) return true;
    if (!Pinned(target))
    {
        LogLine(L"%ls[%d] is not code in a loaded image", table, index);
        return false;
    }
    const MH_STATUS status = MH_CreateHook(target, detour, trampoline);
    if (status != MH_OK || !*trampoline)
    {
        LogLine(L"%ls[%d] can't be hooked (MinHook status %d)", table, index, int(status));
        return false;
    }
    created.push_back(target);
    return true;
}

template<size_t N> bool AddTable(std::vector<void*>& created, void** table, const std::array<HookEntry, N>& entries, const wchar_t* name)
{
    for (const HookEntry& entry : entries)
        if (!AddHook(created, table[entry.index], entry.detour, entry.trampoline, name, entry.index)) return false;
    return true;
}

// A group of hooks that only work together (d3d12taa.1): all of them, or none (those made are taken out again). Each
// on a body of its own; `fresh`: and none on a body another hook was put on before the group (a compute list's group
// may share the direct list's).
template<size_t N> bool AddGroup(std::vector<void*>& created, void** table, const std::array<HookEntry, N>& entries, const wchar_t* name,
    bool fresh)
{
    if (!Distinct(table, entries)) return false;
    const size_t before = created.size();
    bool placed = true;
    for (const HookEntry& entry : entries)
    {
        if (fresh && std::find(created.begin(), created.begin() + std::ptrdiff_t(before), table[entry.index]) != created.begin() + std::ptrdiff_t(before))
            placed = false;
        if (!placed || !AddHook(created, table[entry.index], entry.detour, entry.trampoline, name, entry.index))
        {
            placed = false;
            break;
        }
    }
    if (placed) return true;
    for (size_t index = before; index < created.size(); ++index) MH_RemoveHook(created[index]);
    created.resize(before);
    for (const HookEntry& entry : entries) *entry.trampoline = nullptr;
    return false;
}

bool InstallHooks(ID3D12Device* device)
{
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) return false;

    ComPtr<ID3D12CommandAllocator> directAllocator, computeAllocator;
    ComPtr<ID3D12GraphicsCommandList> direct, compute;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&directAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, directAllocator.Get(), nullptr, IID_PPV_ARGS(&direct)))
        || FAILED(direct->Close()))
        return false;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&computeAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, computeAllocator.Get(), nullptr, IID_PPV_ARGS(&compute)))
        || FAILED(compute->Close()))
        compute.Reset();
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) return false;

    const auto tableOf = [](void* object) noexcept { return *static_cast<void***>(object); };
    std::vector<void*> created;
    void** const directTable = tableOf(direct.Get());
    void** const deviceTable = tableOf(device);
    bool placed = AddTable(created, directTable, DirectEntries<0>(), L"direct list");
    // A runtime without these interfaces has no game that uses them.
    ComPtr<ID3D12GraphicsCommandList4> list4;
    ComPtr<ID3D12GraphicsCommandList6> list6;
    ComPtr<ID3D12GraphicsCommandList7> list7;
    if (placed && SUCCEEDED(direct.As(&list4)) && list4) placed = AddTable(created, tableOf(list4.Get()), RenderPassEntries<0>(), L"direct list4");
    if (placed && SUCCEEDED(direct.As(&list7)) && list7) placed = AddTable(created, tableOf(list7.Get()), EnhancedBarrierEntries<0>(), L"direct list7");
    if (placed && compute && tableOf(compute.Get()) != directTable)
    {
        placed = AddTable(created, tableOf(compute.Get()), ComputeEntries<1>(), L"compute list");
        ComPtr<ID3D12GraphicsCommandList7> compute7;
        if (placed && SUCCEEDED(compute.As(&compute7)) && compute7) placed = AddTable(created, tableOf(compute7.Get()), EnhancedBarrierEntries<1>(), L"compute list7");
    }
    if (placed)
    {
        placed = AddHook(created, deviceTable[kCreateRenderTargetView], reinterpret_cast<void*>(&HookCreateRtv), &gTrampoline<2, kCreateRenderTargetView>, L"device", kCreateRenderTargetView)
            && AddHook(created, deviceTable[kCreateDepthStencilView], reinterpret_cast<void*>(&HookCreateDsv), &gTrampoline<2, kCreateDepthStencilView>, L"device", kCreateDepthStencilView)
            && AddHook(created, deviceTable[kCopyDescriptors], reinterpret_cast<void*>(&HookCopyDescriptors), &gTrampoline<2, kCopyDescriptors>, L"device", kCopyDescriptors)
            && AddHook(created, deviceTable[kCopyDescriptorsSimple], reinterpret_cast<void*>(&HookCopyDescriptorsSimple), &gTrampoline<2, kCopyDescriptorsSimple>, L"device", kCopyDescriptorsSimple)
            && AddHook(created, tableOf(queue.Get())[kExecuteCommandLists], reinterpret_cast<void*>(&HookExecuteCommandLists), &gTrampoline<2, kExecuteCommandLists>, L"queue", kExecuteCommandLists);
    }
    if (placed) {
        ComPtr<ID3D12Fence> sample;
        const bool watch = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&sample))) && sample
            && AddHook(created, tableOf(sample.Get())[kCpuFence], reinterpret_cast<void*>(&HookCpuSignal),
                &gTrampoline<7, kCpuFence>, L"fence", kCpuFence)
            && AddHook(created, tableOf(queue.Get())[kSignalQueue], reinterpret_cast<void*>(&HookQueueSync<true>),
                &gTrampoline<6, kSignalQueue>, L"queue", kSignalQueue)
            && AddHook(created, tableOf(queue.Get())[kWaitQueue], reinterpret_cast<void*>(&HookQueueSync<false>),
                &gTrampoline<6, kWaitQueue>, L"queue", kWaitQueue);
        gObserveTimelines.store(watch, std::memory_order_release);
    }
    if (placed)
    {
        // The observer works without these five; each says so itself when it can't be placed. Without the first, a
        // discarded target is copied as it is. Without the second, mesh-shader draws are not counted. Without the
        // third, a list is not seen until its first Reset. Without either of the last two there is no jitter
        // (SetJitter leaves it off).
        const HookEntry discard = Entry<0, kDiscardResource>(&HookDiscardResource<0>);
        const HookEntry mesh = Entry<0, kDispatchMesh>(&HookDispatchMesh<0>);
        const HookEntry clearState = Entry<0, kClearState>(&HookClearState<0>);
        const HookEntry viewports = Entry<0, kRSSetViewports>(&HookRSSetViewports<0>);
        AddHook(created, directTable[discard.index], discard.detour, discard.trampoline, L"direct list", discard.index);
        if (SUCCEEDED(direct.As(&list6)) && list6) AddHook(created, tableOf(list6.Get())[mesh.index], mesh.detour, mesh.trampoline, L"direct list6", mesh.index);
        AddHook(created, deviceTable[kCreateCommandList], reinterpret_cast<void*>(&HookCreateCommandList), &gTrampoline<2, kCreateCommandList>, L"device", kCreateCommandList);
        AddHook(created, directTable[clearState.index], clearState.detour, clearState.trampoline, L"direct list", clearState.index);
        AddHook(created, directTable[viewports.index], viewports.detour, viewports.trampoline, L"direct list", viewports.index);
    }
    if (placed)
    {
        // V1.8.1: where resources are placed. Each on its own: a texture none of them saw made may share any memory.
        AddHook(created, deviceTable[kCreateCommittedResource], reinterpret_cast<void*>(&HookCreateCommitted),
            &gTrampoline<3, kCreateCommittedResource>, L"device", kCreateCommittedResource);
        AddHook(created, deviceTable[kCreatePlacedResource], reinterpret_cast<void*>(&HookCreatePlaced),
            &gTrampoline<3, kCreatePlacedResource>, L"device", kCreatePlacedResource);
        ComPtr<ID3D12Device8> device8;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device8))) && device8)
        {
            AddHook(created, tableOf(device8.Get())[kCreatePlacedResource1], reinterpret_cast<void*>(&HookCreatePlaced1),
                &gTrampoline<3, kCreatePlacedResource1>, L"device8", kCreatePlacedResource1);
            AddHook(created, tableOf(device8.Get())[kCreateCommittedResource2], reinterpret_cast<void*>(&HookCreateCommitted2),
                &gTrampoline<3, kCreateCommittedResource2>, L"device8", kCreateCommittedResource2);
        }
        ComPtr<ID3D12Device4> device4;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device4))) && device4)
            AddHook(created, tableOf(device4.Get())[kCreateCommittedResource1], reinterpret_cast<void*>(&HookCreateCommitted1),
                &gTrampoline<3, kCreateCommittedResource1>, L"device4", kCreateCommittedResource1);
        ComPtr<ID3D12Device10> device10;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device10))) && device10)
        {
            AddHook(created, tableOf(device10.Get())[kCreatePlacedResource2], reinterpret_cast<void*>(&HookCreatePlaced2),
                &gTrampoline<3, kCreatePlacedResource2>, L"device10", kCreatePlacedResource2);
            AddHook(created, tableOf(device10.Get())[kCreateCommittedResource3], reinterpret_cast<void*>(&HookCreateCommitted3),
                &gTrampoline<3, kCreateCommittedResource3>, L"device10", kCreateCommittedResource3);
        }
        // The game's anti-aliasing pass (d3d12taa.1), which the observer also works without. The device's methods each
        // on their own (without one, the root signatures, pipelines or views it makes are not known); the lists' as one
        // group, and a compute list's own as another.
        AddHook(created, deviceTable[kCreateRootSignature], reinterpret_cast<void*>(&HookCreateRootSignature), &gTrampoline<3, kCreateRootSignature>,
            L"device", kCreateRootSignature);
        AddHook(created, deviceTable[kCreateGraphicsPipelineState], reinterpret_cast<void*>(&HookCreateGraphicsPipeline),
            &gTrampoline<3, kCreateGraphicsPipelineState>, L"device", kCreateGraphicsPipelineState);
        AddHook(created, deviceTable[kCreateComputePipelineState], reinterpret_cast<void*>(&HookCreateComputePipeline),
            &gTrampoline<3, kCreateComputePipelineState>, L"device", kCreateComputePipelineState);
        ComPtr<ID3D12Device2> device2;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device2))) && device2)
            AddHook(created, tableOf(device2.Get())[kCreatePipelineState], reinterpret_cast<void*>(&HookCreatePipelineState),
                &gTrampoline<3, kCreatePipelineState>, L"device2", kCreatePipelineState);
        // Establish library entry points once with a private empty library. No
        // disk I/O, per-game cache mutation or patching on the loading threads.
        D3D12_FEATURE_DATA_SHADER_CACHE cache{};
        ComPtr<ID3D12Device1> device1;
        ComPtr<ID3D12PipelineLibrary> library;
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &cache, sizeof(cache)))
            && (cache.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY)
            && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device1))) && device1
            && SUCCEEDED(device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library))) && library)
        {
            AddHook(created, tableOf(library.Get())[kLoadGraphics], reinterpret_cast<void*>(&HookLoadGraphics),
                &gTrampoline<5, kLoadGraphics>, L"pipeline library", kLoadGraphics);
            AddHook(created, tableOf(library.Get())[kLoadCompute], reinterpret_cast<void*>(&HookLoadCompute),
                &gTrampoline<5, kLoadCompute>, L"pipeline library", kLoadCompute);
            ComPtr<ID3D12PipelineLibrary1> library1;
            if (SUCCEEDED(library.As(&library1)) && library1)
                AddHook(created, tableOf(library1.Get())[kLoadStream], reinterpret_cast<void*>(&HookLoadStream),
                    &gTrampoline<5, kLoadStream>, L"pipeline library1", kLoadStream);
        }
        AddHook(created, deviceTable[kCreateConstantBufferView], reinterpret_cast<void*>(&HookCreateCbv), &gTrampoline<3, kCreateConstantBufferView>,
            L"device", kCreateConstantBufferView);
        AddHook(created, deviceTable[kCreateShaderResourceView], reinterpret_cast<void*>(&HookCreateSrv), &gTrampoline<3, kCreateShaderResourceView>,
            L"device", kCreateShaderResourceView);
        AddHook(created, deviceTable[kCreateUnorderedAccessView], reinterpret_cast<void*>(&HookCreateUav), &gTrampoline<3, kCreateUnorderedAccessView>,
            L"device", kCreateUnorderedAccessView);
        // gamecam.1: the game's upload buffers, where a constant buffer bound by its address is read on the CPU. A
        // buffer of our own gives ID3D12Resource's table. Without these the game's camera is not read (the fill fits it).
        {
            D3D12_HEAP_PROPERTIES upload{};
            upload.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bufferDesc{};
            bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufferDesc.Width = 256;
            bufferDesc.Height = 1;
            bufferDesc.DepthOrArraySize = 1;
            bufferDesc.MipLevels = 1;
            bufferDesc.SampleDesc.Count = 1;
            bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> probe;
            const bool made = gMapped && gCamera && SUCCEEDED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&probe))) && probe;
            const bool mapHooked = made
                && AddHook(created, tableOf(probe.Get())[kResourceMap], reinterpret_cast<void*>(&HookResourceMap), &gTrampoline<4, kResourceMap>,
                    L"resource", kResourceMap)
                && AddHook(created, tableOf(probe.Get())[kResourceUnmap], reinterpret_cast<void*>(&HookResourceUnmap),
                    &gTrampoline<4, kResourceUnmap>, L"resource", kResourceUnmap)
                // A body another hook took already keeps that hook's detour: these are not placed then.
                && gTrampoline<4, kResourceMap> && gTrampoline<4, kResourceUnmap>;
            gMapHooked.store(mapHooked, std::memory_order_release);
            if (!mapHooked)
                LogLine(L"the upload buffers' Map and Unmap hooks could not be placed: the game's camera is read from root constants "
                    L"only (constant buffers not at all; the fill fits the camera there)");
        }
        const bool lists = AddGroup(created, directTable, TaaDirectEntries<0>(), L"direct list", true);
        if (lists && compute && tableOf(compute.Get()) != directTable && !AddGroup(created, tableOf(compute.Get()), TaaComputeEntries<1>(), L"compute list", false))
            LogLine(L"the anti-aliasing pass's compute-list hooks could not be placed: passes on compute queues are not judged");
        const bool made = gTrampoline<3, kCreateRootSignature> && gTrampoline<3, kCreateShaderResourceView> && gTrampoline<3, kCreateUnorderedAccessView>;
        gTaaHooked.store(lists && made, std::memory_order_release);
        if (!lists || !made)
            LogLine(L"the anti-aliasing pass's hooks could not be placed (lists %d, device %d): the game's TAA is not found, and DLSS "
                L"cannot take its place", int(lists), int(made));
    }
    if (placed && gSamplerSlots)
    {
        // mipbias.1: the game's samplers (SamplerMade), which the observer works without. Where the runtime has
        // CreateSampler2, both or neither: a descriptor written past the hooks would leave a handle's entry stale.
        // A body another hook took already keeps that hook's detour: the trampolines say whether these were placed.
        AddHook(created, deviceTable[kCreateSampler], reinterpret_cast<void*>(&HookCreateSampler), &gTrampoline<3, kCreateSampler>,
            L"device", kCreateSampler);
        ComPtr<IUnknown> device11;
        const bool has11 = SUCCEEDED(device->QueryInterface(kDevice11Guid, reinterpret_cast<void**>(device11.GetAddressOf()))) && device11;
        if (has11)
            AddHook(created, tableOf(device11.Get())[kCreateSampler2], reinterpret_cast<void*>(&HookCreateSampler2),
                &gTrampoline<3, kCreateSampler2>, L"device11", kCreateSampler2);
        const bool samplers = gTrampoline<3, kCreateSampler> && (!has11 || gTrampoline<3, kCreateSampler2>);
        gSamplerHooks.store(samplers, std::memory_order_release);
        if (!samplers)
            LogLine(L"mip bias: the samplers' hooks could not be placed (CreateSampler %d, CreateSampler2 %ls): the game's textures keep "
                L"their bias", int(gTrampoline<3, kCreateSampler> != nullptr),
                !has11 ? L"not in this runtime" : gTrampoline<3, kCreateSampler2> ? L"1" : L"0");
    }
    for (size_t index = 0; placed && index < created.size(); ++index) placed = MH_QueueEnableHook(created[index]) == MH_OK;
    if (placed) placed = MH_ApplyQueued() == MH_OK;
    if (!placed)
    {
        for (void* target : created) MH_RemoveHook(target);
        return false;
    }
    gCore->hooks = std::move(created);
    return true;
}

// Disabled, not removed: a detour that is running keeps a working trampoline to return through.
void DisableHooks() noexcept
{
    if (!gCore) return;
    for (void* target : gCore->hooks) MH_DisableHook(target);
}

// Under gAttachMutex. Anti-cheat can load after the device was made, so Attach asks again.
bool RefuseIfAntiCheat() noexcept
{
    for (const wchar_t* name : census_policy::kAntiCheatModules)
    {
        if (!GetModuleHandleW(name)) continue;
        gRefused = true;
        DisableHooks();
        if (Once(kOnceAntiCheat)) LogLine(L"refused: anti-cheat is running in this process (%ls)", name);
        return true;
    }
    return false;
}

// Under gAttachMutex.
bool PlaceHooks(ID3D12Device* device)
{
    if (gHooksPlaced) return true;
    if (gRefused || RefuseIfAntiCheat()) return false;
    if (!gCore) gCore = new Core();
    if (!gTaa) gTaa = new TaaState();
    // gamecam.1: made before the hooks that use them.
    if (!gMapped) gMapped = new (std::nothrow) std::vector<MappedBuffer>();
    if (!gCamera) gCamera = new (std::nothrow) CameraState();
    // mipbias.1: the game's samplers, kept from the first one it makes (never freed).
    if (!gSamplerSlots) {
        try { gSamplerSlots = new SamplerSlots(); } catch (...) { gSamplerSlots = nullptr; }
    }
    gRtvIncrement.store(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV), std::memory_order_relaxed);
    gViewIncrement.store(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), std::memory_order_relaxed);
    gSamplerIncrement.store(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER), std::memory_order_relaxed);
    if (!InstallHooks(device))
    {
        gSamplerHooks.store(false, std::memory_order_release);
        gRefused = true;
        LogLine(L"hooks could not be placed; nothing is observed");
        return false;
    }
    gHooksPlaced = true;
    LogLine(L"hooks placed on %zu function bodies", gCore->hooks.size());
    return true;
}

// Both of the hooks only the jitter needs are in place. Read once a chain is attached, which is after they were made.
bool JitterHooked() noexcept
{
    return gTrampoline<0, kClearState> && gTrampoline<0, kRSSetViewports>;
}

// Under gJitterMutex. The gate goes up, into a new session, before an offset is stored, and comes down after the
// offset is gone: whoever sees an offset sees the gate that was raised for it.
void StoreJitterLocked(uint64_t jitter) noexcept
{
    if (jitter && !(gJitterGate.load(std::memory_order_acquire) & kJitterWanted))
        gJitterGate.fetch_add(kJitterWanted + kJitterSession, std::memory_order_acq_rel);
    gJitter.store(jitter, std::memory_order_release);
    if (!jitter && (gJitterGate.load(std::memory_order_acquire) & kJitterWanted))
        gJitterGate.fetch_sub(kJitterWanted, std::memory_order_acq_rel);
}

// ---- once per frame, on the presenting thread ----
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = subresource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

void LogSkipOnce(Kind kind, Skip skip, uint64_t key) noexcept
{
    if (skip == Skip::eNone || skip == Skip::eNoCapture || skip == Skip::eNoPick || skip == Skip::eIdle) return;
    std::atomic<uint32_t>& logged = gSkipsLogged[kind == Kind::eDepth ? 0 : 1];
    const uint32_t bit = 1u << uint32_t(skip);
    if (logged.fetch_or(bit, std::memory_order_acq_rel) & bit) return;
    LogLine(L"%hs target #%llu is not copied: %hs (said once)", kind == Kind::eDepth ? "depth" : "velocity", static_cast<unsigned long long>(key), SkipName(skip));
}

void RetireLocked(Core& core, ComPtr<ID3D12Resource>&& object)
{
    if (!object) return;
    // More waiting than a fence that never moves could explain: kept rather than released under the GPU.
    if (core.retired.size() >= kMaxRetired) core.parked.emplace_back(std::move(object));
    else core.retired.push_back(Retired{std::move(object), 0});
    object.Reset();
}

// Whether the pick can be copied now, from what the table says about it.
bool EarlierSegment(const Tracked& target) noexcept
{
    return target.kept.object && target.kept.draws && (target.discarded || target.kept.draws > target.tail);
}

// The formats of motion vectors a shader copies value for value (dxbc::ColorsCS): not the integer ones.
bool ReadsAsColor(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: return true;
    default: return false;
    }
}

// MFG Unlock 2.0.0: whether a compute shader may read the depth in the state it is in. The copy below moves it to another
// state, which has to come after every read of it. RE Engine reads its depth on a compute queue, and the fences between
// its queues tell nothing (Resident Evil 4): the copy was refused in every frame. A read beside other reads needs no order.
// 2.1.0: its motion vectors too, which it reads on that queue as well: they were found and refused in every frame, so
// the camera's stood in for them and moving objects ghosted.
bool ReadableNow(const Tracked& target) noexcept
{
    const Shape& shape = target.view.shape;
    if (shape.samples != 1 || shape.layers != 1 || (shape.flags & uint32_t(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))) return false;
    if (target.view.kind != Kind::eDepth) { if (!ReadsAsColor(target.view.viewFormat)) return false; }
    else if (shape.format != live_policy::DepthCopyFormat(shape.format)) return false;   // a typed depth has no such view
    if (!target.enhanced) return target.stateKnown && (UINT(target.state) & UINT(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
    if (!target.layoutKnown) return false;
    switch (target.layout.after) {
    case D3D12_BARRIER_LAYOUT_GENERIC_READ: case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ: case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE: return true;
    default: return false;
    }
}

Skip CopyRefusal(const Core& core, const Pick& pick, const Tracked& target, const ID3D12Device* listDevice, bool& read) noexcept
{
    read = false;
    const Shape& shape = target.view.shape;
    if (shape.samples != 1) return Skip::eMsaa;
    if (!target.view.Valid()) return Skip::eLayout;
    if (shape.flags & uint32_t(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) return Skip::eSimultaneous;   // its state decays behind any barrier
    if (target.view.kind == Kind::eDepth)
    {
        if (live_policy::DepthCopyFormat(shape.format) == DXGI_FORMAT_UNKNOWN) return Skip::eFormat;
    }
    else if (ColorFamily(shape.format) == DXGI_FORMAT_UNKNOWN || ColorFamily(shape.format) != ColorFamily(target.view.viewFormat)) return Skip::eFormat;
    if (target.foreign || !listDevice || listDevice != core.device.Get()) return Skip::eDevice;
    const bool kept = EarlierSegment(target) && target.access.queue == core.reader && !core.stats.unseen;
    if (!kept && target.discarded) return Skip::eDiscarded;
    if (!target.draws) return Skip::eIdle;
    if (!kept && !target.tail) return Skip::eCleared;
    if (target.unorderedFrame == core.frame || !core.ordering.Follows(core.reader, target.access, target.accessFrom)) return Skip::eQueueOrder;
    // A segment kept is a copy of ours, which the game's readers do not touch.
    if (!kept) {
        const bool ahead = target.readers.Ahead(core.ordering, core.reader) != order::kInvalid;
        const bool readable = (ahead || pick.read) && !core.readFailed && ReadableNow(target);
        if (ahead && !readable) return Skip::eQueueOrder;
        read = readable;   // once it was needed it stays, so the copy is not made anew each time the order is known
    }
    if (kept) return pick.held ? Skip::eNone : Skip::eNoReference;
    if (target.enhanced) {
        if (!target.layoutKnown) return Skip::eEnhanced;
    } else if (!target.stateKnown) return target.stateWhy;
    if (!pick.held) return Skip::eNoReference;
    return Skip::eNone;
}

// V1.8.1: what about the queues' order is not known, each time that changes (up to 12 lines a chain).
void NoteOrderLocked(Core& core, Kind kind, const Tracked& target)
{
    const bool crossed = target.unorderedFrame == core.frame;
    const bool after = core.ordering.Follows(core.reader, target.access, target.accessFrom);
    const uint32_t ahead = target.readers.Ahead(core.ordering, core.reader), mask = target.readers.Mask();
    const uint64_t now = 1ull | (uint64_t(kind == Kind::eDepth) << 1) | (uint64_t(crossed) << 2) | (uint64_t(after) << 3)
        | (uint64_t(ahead & 0xFFu) << 8) | (uint64_t(target.access.queue & 0xFFu) << 16) | (uint64_t(mask) << 32);
    if (now == core.orderNoted || core.orderNotes >= 12) return;
    core.orderNoted = now;
    ++core.orderNotes;
    LogLine(L"%hs target #%llu, queue order: last drawn or moved on queue %d, presented on queue %d (known to come after it: %d, "
        L"out of order this frame: %d); read on queues 0x%X, not known to be done: %d; %u of %u fences say nothing; format %u, state %hs0x%X",
        kind == Kind::eDepth ? "depth" : "velocity", static_cast<unsigned long long>(target.view.key), int(target.access.queue),
        int(core.reader), int(after), int(crossed), mask, ahead == order::kInvalid ? -1 : int(ahead), core.ordering.Refused(),
        KnownFences(core), unsigned(target.view.shape.format), target.stateKnown ? "" : "not known ", unsigned(target.state));
}

constexpr uint32_t kReadViews = 64;   // pairs: two depths a frame, far more frames than are ever in flight

bool EnsureReaderLocked(Core& core, Kind kind) noexcept
try
{
    const bool depth = kind == Kind::eDepth;
    ComPtr<ID3D12PipelineState>& reader = depth ? core.readPipeline : core.readColors;
    if (core.readFailed) return false;
    if (core.readRoot && reader && core.readHeap) return true;
    const auto fail = [&](const char* step, HRESULT hr) {
        core.readFailed = true;
        LogLine(L"a target cannot be read in place: %hs 0x%08X", step, unsigned(hr));
        return false;
    };
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    HRESULT hr = S_OK;
    if (!core.readRoot) {
        const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        if (!serialize) return fail("root_serializer_unavailable", E_NOINTERFACE);
        const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER parameters[2]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[0].Constants.Num32BitValues = 4;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[1].DescriptorTable = {2, ranges};
        D3D12_ROOT_SIGNATURE_DESC rootDesc{};
        rootDesc.NumParameters = 2;
        rootDesc.pParameters = parameters;
        ComPtr<ID3DBlob> blob;
        hr = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
        if (FAILED(hr) || !blob) return fail("root_signature", hr);
        hr = core.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(core.readRoot.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return fail("root_signature_object", hr);
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = core.readRoot.Get();
    pipeline.CS = depth ? dxbc::DepthCS : dxbc::ColorsCS;
    hr = core.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(reader.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return fail("pipeline", hr);
    if (!core.readHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = kReadViews * 2;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = core.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(core.readHeap.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return fail("heap", hr);
    }
    LogLine(L"%hs: read by a shader in the state the game left it in, since another queue of the game's may still be reading it", depth ? "depth" : "motion vectors");
    return true;
}
catch (...) { core.readFailed = true; return false; }

// The depth plane of `from` into `to` (R32), or its motion vectors into their own format, with no barrier on the game's texture.
void RecordReadLocked(Core& core, ID3D12GraphicsCommandList* list, const Tracked& target, ID3D12Resource* from, ID3D12Resource* to, uint32_t width, uint32_t height) noexcept
{
    const UINT step = core.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const uint32_t pair = core.readNext++ % kReadViews * 2;
    const SIZE_T cpu = core.readHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(pair) * step;
    const bool depth = target.view.kind == Kind::eDepth;
    D3D12_SHADER_RESOURCE_VIEW_DESC source{};
    source.Format = depth ? live_policy::DepthReadFormat(target.view.shape.format) : target.view.viewFormat;
    source.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    source.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    source.Texture2D.MostDetailedMip = target.view.mip;
    source.Texture2D.MipLevels = 1;
    core.device->CreateShaderResourceView(from, &source, {cpu});
    D3D12_UNORDERED_ACCESS_VIEW_DESC written{};
    written.Format = depth ? DXGI_FORMAT_R32_FLOAT : target.view.viewFormat;
    written.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    core.device->CreateUnorderedAccessView(to, nullptr, &written, {cpu + step});
    auto barrier = Transition(to, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1, &barrier);
    ID3D12DescriptorHeap* const heaps[] = {core.readHeap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(core.readRoot.Get());
    list->SetPipelineState(depth ? core.readPipeline.Get() : core.readColors.Get());
    const UINT region[4] = {};
    list->SetComputeRoot32BitConstants(0, 4, region, 0);
    list->SetComputeRootDescriptorTable(1, {core.readHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(pair) * step});
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
}

// Under the core mutex, on the presenting thread: the copy of one pick onto the feed's list. True: recorded.
bool CopyPickLocked(Core& core, Pick& pick, Kind kind, ID3D12GraphicsCommandList* list, const ID3D12Device* listDevice)
{
    pick.copied = false;
    if (!pick.key)
    {
        pick.why = Skip::eNoPick;
        return false;
    }
    const Tracked* const target = FindTrackedLocked(core, pick.key);
    bool read = false;
    pick.why = target ? CopyRefusal(core, pick, *target, listDevice, read) : Skip::eIdle;
    if (pick.why == Skip::eNone && read && !EnsureReaderLocked(core, kind)) pick.why = Skip::eQueueOrder;
    D3D12_RESOURCE_DESC source{};
    if (pick.why == Skip::eNone && (!SafeDescribe(pick.held.Get(), source) || !(ShapeOf(source) == target->view.shape))) pick.why = Skip::eChanged;
    if (pick.why != Skip::eNone)
    {
        LogSkipOnce(kind, pick.why, pick.key);
        if (pick.why == Skip::eQueueOrder && target) NoteOrderLocked(core, kind, *target);
        return false;
    }

    const bool kept = EarlierSegment(*target) && target->access.queue == core.reader && !core.stats.unseen;
    ComPtr<ID3D12Resource> original;
    if (kept && (FAILED(snapshot::Existing(pick.held.Get(),snapshot::kAttachment,original))
        || !original || original.Get() != target->kept.object)) {
        pick.why = Skip::eChanged;
        return false;
    }
    ComPtr<ID3D12GraphicsCommandList7> enhanced;
    if (!kept && !read && target->enhanced && (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT
        || FAILED(list->QueryInterface(IID_PPV_ARGS(&enhanced))) || !enhanced)) {
        pick.why = Skip::eEnhanced;
        return false;
    }
    Shape shape = target->view.shape;
    shape.width = target->view.Width();
    shape.height = target->view.Height();
    const UINT sub = kept ? 0 : target->view.Sub();
    const DXGI_FORMAT format = read && kind == Kind::eDepth ? DXGI_FORMAT_R32_TYPELESS
        : kind == Kind::eDepth ? live_policy::DepthCopyFormat(shape.format) : target->view.viewFormat;
    if (!pick.copy || pick.read != read || !(pick.copyOf == shape) || pick.copyFormat != format)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = shape.width;
        desc.Height = shape.height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        // A depth copy stays a depth-stencil texture of the typeless family, which is what a copy between the two
        // needs, and a shader may read it.
        desc.Flags = read ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : kind == Kind::eDepth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> fresh;
        if (FAILED(core.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                IID_PPV_ARGS(&fresh))) || !fresh)
        {
            pick.why = Skip::eCreate;
            LogSkipOnce(kind, pick.why, pick.key);
            return false;
        }
        RetireLocked(core, std::move(pick.copy));   // a list still in flight may read it
        pick.copy = std::move(fresh);
        pick.copyOf = shape;
        pick.copyFormat = format;
        pick.read = read;
        pick.copyKey = 0;
    }

    // From here to the last barrier nothing may fail: the game's texture has to end in the state it was found in.
    ID3D12Resource* const from = kept ? original.Get() : pick.held.Get();
    ID3D12Resource* const to = pick.copy.Get();
    const D3D12_RESOURCE_STATES found = kept ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : target->state;
    const bool leave = (kept || !target->enhanced) && (UINT(found) & UINT(D3D12_RESOURCE_STATE_COPY_SOURCE)) == 0;
    const auto changeLayout = [&](bool restore) noexcept {
        if (!enhanced || target->layout.after == D3D12_BARRIER_LAYOUT_COPY_SOURCE) return;
        const auto transition = order::ForCopy(from, target->layout.after, restore, target->view.mip, target->view.slice);
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &transition;
        enhanced->Barrier(1, &group);
    };
    if (read) RecordReadLocked(core, list, *target, from, to, shape.width, shape.height);
    else {
    changeLayout(false);
    const bool planes = live_policy::DepthCopyFormat(shape.format) == DXGI_FORMAT_R32G8X24_TYPELESS || live_policy::DepthCopyFormat(shape.format) == DXGI_FORMAT_R24G8_TYPELESS;
    D3D12_RESOURCE_BARRIER barriers[2];
    UINT count = 0;
    if (leave) barriers[count++] = Transition(from, sub, found, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barriers[count++] = Transition(to, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(count, barriers);
    if (shape.mips == 1 && shape.layers == 1 && !planes) list->CopyResource(to, from);
    else
    {
        // More than one subresource: only the first is in a known state, and only it is wanted (mip 0 of the depth plane).
        D3D12_TEXTURE_COPY_LOCATION destination{}, origin{};
        destination.pResource = to;
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;
        origin.pResource = from;
        origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        origin.SubresourceIndex = sub;
        list->CopyTextureRegion(&destination, 0, 0, 0, &origin, nullptr);
    }
    count = 0;
    changeLayout(true);
    if (leave) barriers[count++] = Transition(from, sub, D3D12_RESOURCE_STATE_COPY_SOURCE, found);
    barriers[count++] = Transition(to, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(count, barriers);
    }

    pick.copyKey = pick.key;
    pick.copyDraws = kept ? target->kept.draws : target->tail;
    pick.copyRegion = kept ? target->kept.region : target->windows.Resolve(shape.width, shape.height);
    pick.copyJitter = kept ? target->kept.jitter : target->jitter;
    pick.copyMoved = kept ? target->kept.moved : target->movedDraws != 0;
    pick.copyMixed = kept ? target->kept.mixed : MixedOffsets(*target);
    pick.copyDirection = kept ? target->kept.direction : target->direction;
    pick.fromSegment = kept;
    pick.copied = true;
    return true;
}

void ChangePickLocked(Core& core, Pick& pick, uint64_t key, const char* name)
{
    RetireLocked(core, std::move(pick.held));
    pick.key = key;
    pick.copyKey = 0;   // the copy holds another target's contents
    pick.copied = false;
    if (core.pickLogs >= kMaxPickLogs) return;
    ++core.pickLogs;
    const Tracked* const target = FindTrackedLocked(core, key);
    if (!target)
    {
        LogLine(L"%hs pick: none", name);
        return;
    }
    char format[24]{};
    FormatText(target->view.viewFormat, format, sizeof(format));
    LogLine(L"%hs pick: #%llu %hs %ux%u samples=%u draws=%u memory=%hs%hs", name, static_cast<unsigned long long>(key), format, target->view.Width(),
        target->view.Height(), unsigned(target->view.shape.samples), target->draws,
        target->view.place.own ? "its_own" : target->view.place.Known() ? "placed" : "unknown", core.pickLogs == kMaxPickLogs ? " (last time this is said)" : "");
}

// The picks for the next frame, from the frame that just ended.
void UpdatePicksLocked(Core& core)
{
    live_policy::DepthUse depthUses[kMaxTracked];
    VelocityUse velocityUses[kMaxTracked];
    size_t depthCount = 0, velocityCount = 0;
    graph::Candidate candidates[kMaxTracked]{};
    uint32_t count = 0;
    // V1.8.1: an engine whose targets come from a pool (Unreal Engine 5's transient allocator) draws its motion vectors
    // into another texture of the same kind from one frame to the next. When the pick was not drawn and exactly one
    // other of its kind was, that one was the pick in this frame.
    uint64_t twin = 0;
    if (const Tracked* const picked = FindTrackedLocked(core, core.velocity.key); picked && !picked->draws) {
        uint32_t twins = 0;
        for (const Tracked& target : core.tracked)
            if (!target.dead && !target.foreign && target.draws && target.view.kind == Kind::eVelocity && target.view.key != picked->view.key
                && target.view.shape == picked->view.shape && target.view.viewFormat == picked->view.viewFormat
                && target.view.mip == picked->view.mip && target.view.slice == picked->view.slice) {
                twin = target.view.key;
                ++twins;
            }
        if (twins != 1) twin = 0;
    }
    const auto keyOf = [&](const Tracked& target) { return twin && target.view.key == twin ? core.velocity.key : target.view.key; };
    for (const Tracked& target : core.tracked) {
        if (target.dead || target.foreign || !target.draws || count >= kMaxTracked
            || !live_policy::SceneSized(target.view.Width(), target.view.Height(), core.outputWidth, core.outputHeight)) continue;
        candidates[count++] = {GraphId(target.view.resource,target.view.Sub()), keyOf(target),
            target.view.kind == Kind::eVelocity, target.draws, live_policy::VelocityRank(target.view.viewFormat)};
    }
    const uint64_t old = core.graph.Layout();
    core.graph.Finish(core.displayed, candidates, count, core.frame);
    core.displayed = 0;
    for (auto& submission : core.traced) submission.begin = submission.end = 0;   // their steps went with the frame's
    if ((old != core.graph.Layout() && core.frame < 600) || core.frame % 600 == 1)
        LogLine(L"scene graph D3D12: visited=%u temporal=%u others=%u partial=%u views=%zu incomplete=%d why=%hs steps=%zu depth=%llu "
            L"of %u motion=%llu layout=%llx",
            core.graph.last.visited, core.graph.last.temporal, core.graph.last.others, core.graph.last.partial, core.bindings.Made(),
            int(core.graph.last.incomplete),
            *core.graph.lastWhy ? core.graph.lastWhy : "-", core.graph.lastSteps,
            static_cast<unsigned long long>(core.depth.key), core.graph.last.leadingCount, static_cast<unsigned long long>(core.graph.Motion()),
            static_cast<unsigned long long>(core.graph.Layout()));
    for (const Tracked& target : core.tracked)
    {
        if (target.dead || !target.draws || !live_policy::SceneSized(target.view.Width(), target.view.Height(), core.outputWidth, core.outputHeight)) continue;
        if (target.view.kind == Kind::eDepth && depthCount < kMaxTracked) depthUses[depthCount++] = live_policy::DepthUse{target.view.key, target.draws};
        else if (target.view.kind == Kind::eVelocity && velocityCount < kMaxTracked
            && !core.graph.feedback.Rejected(target.view.key, core.frame))
            velocityUses[velocityCount++] = VelocityUse{keyOf(target), live_policy::VelocityRank(target.view.viewFormat), target.draws};
    }
    const uint64_t depthKey = core.depthPicker.Update(depthUses, depthCount, core.graph.Preferred(false,core.frame));
    if (depthKey != core.depth.key) ChangePickLocked(core, core.depth, depthKey, "depth");
    if (core.graph.feedback.Rejected(core.velocity.key, core.frame)) core.velocityPicker.Forget(core.velocity.key);
    const uint64_t velocityKey = core.velocityPicker.Update(velocityUses, velocityCount, core.graph.Preferred(true,core.frame));
    if (velocityKey != core.velocity.key) ChangePickLocked(core, core.velocity, velocityKey, "velocity");
    const auto otherDepth = core.graph.Alternative(candidates,count,false,depthKey,core.frame);
    const auto otherVelocity = core.graph.Alternative(candidates,count,true,velocityKey,core.frame);
    if (core.otherDepth.key != otherDepth) ChangePickLocked(core,core.otherDepth,otherDepth,"alternate depth");
    if (core.otherVelocity.key != otherVelocity) ChangePickLocked(core,core.otherVelocity,otherVelocity,"alternate velocity");
}

ULONG References(ID3D12Resource* resource) noexcept
{
    resource->AddRef();
    return resource->Release();
}

// A pick whose only reference is ours has been released by the game: the texture goes once the GPU is done with it,
// and the pickers start over for it.
void ProbePicksLocked(Core& core)
{
    for (Pick* const pick : {&core.depth, &core.velocity, &core.otherDepth, &core.otherVelocity})
    {
        if (!pick->key) continue;
        Tracked* const target = FindTrackedLocked(core, pick->key);
        if (!target || (pick->held && References(pick->held.Get()) == 1))
        {
            if (pick->held) core.registry.erase(pick->held.Get());
            RetireLocked(core, std::move(pick->held));
            if (target) target->dead = true;
            if (pick == &core.depth) core.depthPicker.Forget(pick->key);
            else if (pick == &core.velocity) core.velocityPicker.Forget(pick->key);
            pick->key = 0;
            pick->copyKey = 0;
            continue;
        }
        if (pick->held && target->lastFrame + kForgetFrames < core.frame) RetireLocked(core, std::move(pick->held));
    }
}

void SnapshotLocked(Core& core) noexcept
{
    Shown shown;
    shown.valid = true;
    shown.outputWidth = core.outputWidth;
    shown.outputHeight = core.outputHeight;
    shown.stats = core.stats;
    // The queue that used the depth last, the one that presents, and the fences that say nothing any more.
    const Tracked* const used = FindTrackedLocked(core, core.depth.key);
    shown.depthQueue = used && used->access.queue < order::kQueues ? int(used->access.queue) : -1;
    shown.reader = core.reader < order::kQueues ? int(core.reader) : -1;
    shown.fencesRefused = core.ordering.Refused();
    shown.fencesKnown = KnownFences(core);
    if (used) {
        shown.depthReaders = used->readers.Mask();
        const uint32_t ahead = used->readers.Ahead(core.ordering, core.reader);
        shown.depthAhead = ahead == order::kInvalid ? -1 : int(ahead);
    }
    for (const Tracked& target : core.tracked)
    {
        if (target.dead || !target.draws || !live_policy::SceneSized(target.view.Width(), target.view.Height(), core.outputWidth, core.outputHeight)) continue;
        if (target.view.kind == Kind::eDepth) ++shown.depthTargets;
        else ++shown.velocityCandidates;
    }
    shown.depthKey = core.depth.key;
    shown.depthSkip = core.depth.key ? core.depth.why : Skip::eNoPick;
    if (const Tracked* const target = FindTrackedLocked(core, core.depth.key))
    {
        shown.depthFormat = target->view.viewFormat;
        shown.depthWidth = target->view.Width();
        shown.depthHeight = target->view.Height();
        shown.depthDraws = target->draws;
        shown.depthClears = target->clears;
        shown.depthTail = target->tail;
        shown.depthStateKnown = target->stateKnown && !target->enhanced;
        shown.depthState = uint32_t(target->state);
        shown.depthStateWhy = target->enhanced ? Skip::eEnhanced : target->stateWhy;
        shown.reversedKnown = target->direction.known;
        shown.reversed = target->direction.reversed;
        shown.jitter = target->jitter;
        shown.jittered = target->movedDraws != 0;
        shown.jitterMixed = MixedOffsets(*target);
    }
    shown.velocityKey = core.velocity.key;
    shown.velocitySkip = core.velocity.key ? core.velocity.why : Skip::eNoPick;
    if (const Tracked* const target = FindTrackedLocked(core, core.velocity.key))
    {
        shown.velocityFormat = target->view.viewFormat;
        shown.velocityDraws = target->draws;
        shown.velocityStateKnown = target->stateKnown && !target->enhanced;
        shown.velocityState = uint32_t(target->state);
        shown.velocityStateWhy = target->enhanced ? Skip::eEnhanced : target->stateWhy;
    }
    core.shown = shown;
}

// What the presenting queue has finished with goes to `finished`, which the caller releases outside the lock.
void CollectRetiredLocked(Core& core, std::vector<ComPtr<ID3D12Resource>>& finished)
{
    if (core.retired.empty() || !core.fence || !core.queue) return;
    bool waiting = false;
    for (const Retired& retired : core.retired) waiting = waiting || !retired.fence;
    if (waiting && SUCCEEDED(core.queue->Signal(core.fence.Get(), core.fenceValue + 1)))
    {
        ++core.fenceValue;
        for (Retired& retired : core.retired)
            if (!retired.fence) retired.fence = core.fenceValue;
    }
    const uint64_t completed = core.fence->GetCompletedValue();
    if (completed == UINT64_MAX) return;
    for (size_t index = 0; index < core.retired.size();)
    {
        Retired& retired = core.retired[index];
        if (!retired.fence || retired.fence > completed)
        {
            ++index;
            continue;
        }
        finished.push_back(std::move(retired.object));
        if (index + 1 != core.retired.size()) retired = std::move(core.retired.back());
        core.retired.pop_back();
    }
}

// ---- the game's anti-aliasing pass (d3d12taa.1), once per frame ----
// The picks for the passes the game records next, and the scene's size (the velocity pick's).
void PublishPicksLocked(Core& core, uint32_t& sceneWidth, uint32_t& sceneHeight) noexcept
{
    PickShape depth, velocity;
    if (const Tracked* const target = FindTrackedLocked(core, core.depth.key); target && !target->foreign)
    {
        depth.resource = target->view.SingleBase() ? target->view.resource : nullptr;
        depth.key = target->view.key;
        depth.format = target->view.shape.format;
        depth.viewFormat = target->view.viewFormat;
        depth.width = target->view.Width();
        depth.height = target->view.Height();
        depth.draws = target->draws;
        depth.reversedKnown = target->direction.known;
        depth.reversed = target->direction.reversed;
    }
    if (const Tracked* const target = FindTrackedLocked(core, core.velocity.key); target && !target->foreign)
    {
        velocity.resource = target->view.SingleBase() ? target->view.resource : nullptr;
        velocity.key = target->view.key;
        velocity.format = target->view.shape.format;
        velocity.viewFormat = target->view.viewFormat;
        velocity.width = target->view.Width();
        velocity.height = target->view.Height();
        velocity.draws = target->draws;
    }
    sceneWidth = velocity.width;
    sceneHeight = velocity.height;
    SrwExclusive guard(gPicksLock);
    gDepthShape = depth;
    gVelocityShape = velocity;
    gTracedLayout = core.graph.Layout();
    gTracedPipeline = gTracedLayout && core.graph.Motion() == velocity.key && core.graph.DepthFits(depth.key)
        ? core.graph.last.pipeline : 0;
    gTracedOutputs = core.graph.last.outputs;
    gDisplayedSlot = core.graph.last.displayedSlot;
}

// Where in the copier's buffers a pending frame's slot lies.
uint64_t ConstantsOffset(uint32_t entry, uint32_t slot) noexcept
{
    return (uint64_t(entry) * kDumpSlots + slot) * kDumpBytes;
}

// The copier: a root signature (b0 a root constant buffer, b1 two root constants, u0 a root UAV), its pipeline, a
// buffer the copies go into and one they are read back from. Made once, on the attached device.
bool EnsureCopierLocked(Core& core) noexcept
try
{
    if (core.copyFailed) return false;
    if (core.copyRoot && core.copyPipeline && core.copyBuffer && core.copyReadback && core.copyMapped) return true;
    const auto fail = [&](const char* step, HRESULT hr) {
        core.copyFailed = true;
        if (Once(kOnceCopier)) LogLine(L"the anti-aliasing pass's constant buffers cannot be read: %hs 0x%08X", step, unsigned(hr));
        return false;
    };
    if (!core.device) return fail("device", E_POINTER);
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (!serialize) return fail("root_serializer_unavailable", E_NOINTERFACE);
    ComPtr<ID3DBlob> blob;
    D3D12_ROOT_PARAMETER parameters[3]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].Descriptor.ShaderRegister = 0;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants.ShaderRegister = 1;
    parameters[1].Constants.Num32BitValues = 2;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[2].Descriptor.ShaderRegister = 0;
    for (D3D12_ROOT_PARAMETER& parameter : parameters) parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = UINT(std::size(parameters));
    rootDesc.pParameters = parameters;
    HRESULT hr = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
    if (FAILED(hr) || !blob) return fail("root_signature", hr);
    hr = core.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(core.copyRoot.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return fail("root_signature_object", hr);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
    pipelineDesc.pRootSignature = core.copyRoot.Get();
    pipelineDesc.CS = dxbc::CopyCS;
    hr = core.device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(core.copyPipeline.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return fail("pipeline", hr);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = ConstantsOffset(kConstantsInFlight, 0);
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // A buffer: promoted to UNORDERED_ACCESS by the copies' writes, and back to COMMON once the list has run.
    hr = core.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(core.copyBuffer.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return fail("buffer", hr);
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    bufferDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    hr = core.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(core.copyReadback.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) return fail("readback", hr);
    void* mapped = nullptr;
    hr = core.copyReadback->Map(0, nullptr, &mapped);
    if (FAILED(hr) || !mapped) return fail("map", hr);
    core.copyMapped = static_cast<const uint8_t*>(mapped);
    return true;
}
catch (...) { return false; }

// At Capture, on the feed's list: this frame's anti-aliasing constants, root constants as they were set and constant
// buffers copied, for EndFrame's fence to let them be read.
void RecordConstantsLocked(Core& core, ID3D12GraphicsCommandList* list, const TaaFrame& frame) noexcept
{
    if (!frame.found || !frame.sourceCount) return;
    uint32_t vacant = kConstantsInFlight;
    for (uint32_t index = 0; index < kConstantsInFlight && vacant == kConstantsInFlight; ++index)
        if (!core.pending[index].frame) vacant = index;
    if (vacant == kConstantsInFlight)
    {
        std::lock_guard taaLock(gTaaMutex);
        ++gTaa->gaps;   // a gap in the history: the finder waits for a full run of frames again
        return;
    }
    ConstantsPending& pending = core.pending[vacant];
    std::memset(pending.bytes, 0, sizeof(pending.bytes));
    std::memset(pending.count, 0, sizeof(pending.count));
    bool buffers = false;
    const uint32_t sources = (std::min)(frame.sourceCount, kDumpSlots);
    for (uint32_t slot = 0; slot < sources; ++slot)
    {
        const ConstantSource& source = frame.sources[slot];
        pending.parameter[slot] = source.parameter;
        if (source.kind == 1)
        {
            pending.count[slot] = (std::min)(source.count, kMaxRootValues);
            std::memcpy(pending.values[slot], source.values, sizeof(uint32_t) * pending.count[slot]);
        }
        else if (source.kind == 2 && source.bytes) buffers = true;
    }
    if (buffers && EnsureCopierLocked(core))
    {
        list->SetComputeRootSignature(core.copyRoot.Get());
        list->SetPipelineState(core.copyPipeline.Get());
        list->SetComputeRootUnorderedAccessView(2, core.copyBuffer->GetGPUVirtualAddress());
        for (uint32_t slot = 0; slot < sources; ++slot)
        {
            const ConstantSource& source = frame.sources[slot];
            if (source.kind != 2 || !source.bytes) continue;
            const UINT copy[2] = {source.bytes / 16, UINT(ConstantsOffset(vacant, slot) / 16)};
            list->SetComputeRootConstantBufferView(0, source.address);
            list->SetComputeRoot32BitConstants(1, 2, copy, 0);
            list->Dispatch((copy[0] + 63) / 64, 1, 1);
            pending.bytes[slot] = source.bytes;
        }
        const D3D12_RESOURCE_BARRIER leaving = Transition(core.copyBuffer.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &leaving);
        list->CopyBufferRegion(core.copyReadback.Get(), ConstantsOffset(vacant, 0), core.copyBuffer.Get(), ConstantsOffset(vacant, 0),
            uint64_t(kDumpSlots) * kDumpBytes);
    }
    pending.generation = frame.generation;
    pending.frame = frame.frame;
    pending.fence = 0;
}

// Whether the history holds the `frames` frames up to `last`, every one of them.
bool InRowLocked(const TaaState& taa, uint64_t last, uint32_t frames) noexcept
{
    if (!taa.history || last < frames) return false;
    for (uint64_t frame = last + 1 - frames; frame <= last; ++frame)
        if (taa.history[frame % kConstantsHistory].frame != frame) return false;
    return true;
}

// The first frames of the pass's constants, once: what each source holds and what changes.
void LogConstantsLocked(const TaaState& taa, uint64_t last) noexcept
{
    const uint64_t first = last + 1 - kDumpFrames;
    LogLine(L"game temporal_aa constants over %u frames (its camera offset is among the values that change from frame to frame):", kDumpFrames);
    wchar_t values[400];
    const ConstantsEntry& head = taa.history[first % kConstantsHistory];
    for (uint32_t slot = 0; slot < kDumpSlots; ++slot)
    {
        if (!taa.bytes[slot]) continue;
        uint32_t floats = 0;
        for (uint32_t index = 0; index < kDumpFloats; ++index)
            if (!std::isnan(head.values[slot * kDumpFloats + index])) floats = index + 1;
        bool changes[kDumpFloats]{};
        uint32_t changing = 0;
        for (uint32_t index = 0; index < floats; ++index)
        {
            for (uint64_t frame = first + 1; frame <= last && !changes[index]; ++frame)
                changes[index] = !live_policy::SameBits(taa.history[frame % kConstantsHistory].values[slot * kDumpFloats + index],
                    head.values[slot * kDumpFloats + index]);
            if (changes[index]) ++changing;
        }
        LogLine(L"  source %u: root parameter %u, %u bytes read, %u floats, %u change", slot, taa.parameter[slot], taa.bytes[slot], floats, changing);
        for (uint32_t at = 0; at < floats && at < kLogFirstFloats; at += 16)
        {
            size_t used = 0;
            values[0] = 0;
            for (uint32_t index = at; index < floats && index < at + 16; ++index)
            {
                const int wrote = swprintf_s(values + used, std::size(values) - used, L" %.6g", double(head.values[slot * kDumpFloats + index]));
                if (wrote > 0) used += size_t(wrote);
            }
            LogLine(L"  source %u floats %u-%u (first frame):%ls", slot, at, (std::min)(floats, at + 16) - 1, values);
        }
        uint32_t listed = 0;
        for (uint32_t index = 0; index < floats && listed < kLogChanging; ++index)
        {
            if (!changes[index]) continue;
            ++listed;
            size_t used = 0;
            values[0] = 0;
            for (uint64_t frame = first; frame <= last; ++frame)
            {
                const int wrote = swprintf_s(values + used, std::size(values) - used, L" %.6g",
                    double(taa.history[frame % kConstantsHistory].values[slot * kDumpFloats + index]));
                if (wrote > 0) used += size_t(wrote);
            }
            LogLine(L"  source %u float %u by frame:%ls", slot, index, values);
        }
    }
}

// A frame's constants in: with the offset known, whether it repeated as foreseen (four misses in a row lose it);
// without it, every eighth frame a search over the last kJitterFrames (live_policy::FindGameJitter).
void CheckJitterLocked(TaaState& taa, const ConstantsEntry& entry, uint32_t sceneWidth, uint32_t sceneHeight) noexcept
{
    const live_policy::GameJitterFind& known = taa.jitter;
    if (known.found)
    {
        if (entry.frame <= known.period) return;
        const ConstantsEntry& before = taa.history[(entry.frame - known.period) % kConstantsHistory];
        if (before.frame != entry.frame - known.period) return;
        if (live_policy::SameBits(entry.values[known.index], before.values[known.index])
            && live_policy::SameBits(entry.values[known.index + 1], before.values[known.index + 1]))
        {
            taa.misses = 0;
            return;
        }
        if (++taa.misses < 4) return;
        LogLine(L"game camera offset lost: it no longer repeats every %u frames (%u misses in a row); the game's temporal_aa is "
            L"kept until it is found again", known.period, taa.misses);
        taa.jitter = live_policy::GameJitterFind{};
        taa.misses = 0;
        taa.lostAt = entry.frame;
        ++taa.losses;
        return;
    }
    // floor.2: first where it was, over the last few periods only (a change of resolution loses it there).
    if (taa.remembered.found && sceneWidth && sceneHeight)
    {
        const uint32_t frames = (std::min)(kJitterFrames, (std::max)(16u, 3 * taa.remembered.period));
        if (InRowLocked(taa, entry.frame, frames))
        {
            const uint64_t from = entry.frame + 1 - frames;
            for (uint32_t row = 0; row < frames; ++row)
                std::memcpy(taa.rows.get() + size_t(row) * kConstantFloats, taa.history[(from + row) % kConstantsHistory].values,
                    sizeof(float) * kConstantFloats);
            const live_policy::GameJitterFind again = live_policy::RefindGameJitter(taa.rows.get(), frames, kConstantFloats,
                taa.remembered, sceneWidth, sceneHeight);
            if (again.found)
            {
                taa.jitter = again;
                taa.remembered = again;
                taa.misses = 0;
                ++taa.refinds;
                LogLine(L"game camera offset found again where it was (floats %u-%u, every %u frames, %hs, x %.1f y %.1f pixels per unit "
                    L"at %ux%u), %llu frames after it was lost; DLSS is given it from the next frame on", again.index % kDumpFloats,
                    again.index % kDumpFloats + 1, again.period, again.unit, double(again.scaleX), double(again.scaleY), sceneWidth,
                    sceneHeight, static_cast<unsigned long long>(taa.lostAt && entry.frame > taa.lostAt ? entry.frame - taa.lostAt : 0));
                return;
            }
        }
    }
    if (entry.frame % 8 || !InRowLocked(taa, entry.frame, kJitterFrames) || !sceneWidth || !sceneHeight) return;
    const uint64_t first = entry.frame + 1 - kJitterFrames;
    for (uint32_t row = 0; row < kJitterFrames; ++row)
        std::memcpy(taa.rows.get() + size_t(row) * kConstantFloats, taa.history[(first + row) % kConstantsHistory].values,
            sizeof(float) * kConstantFloats);
    const live_policy::GameJitterFind find = live_policy::FindGameJitter(taa.rows.get(), kJitterFrames, kConstantFloats, kDumpFloats,
        sceneWidth, sceneHeight);
    if (!find.found)
    {
        const ULONGLONG now = GetTickCount64();
        if (!taa.searchLogged || now - taa.searchLoggedAt >= 60000)
        {
            taa.searchLogged = true;
            taa.searchLoggedAt = now;
            char nearest[160] = "none";
            if (find.nearIndex >= 0)
                std::snprintf(nearest, sizeof(nearest), "source %u floats %u-%u every %u frames, reaching %g and %g as stored",
                    uint32_t(find.nearIndex) / kDumpFloats, uint32_t(find.nearIndex) % kDumpFloats, uint32_t(find.nearIndex) % kDumpFloats + 1,
                    find.nearPeriod, double(find.nearX), double(find.nearY));
            LogLine(L"game camera offset not found in its temporal_aa constants yet (%u candidate pairs over %u frames; passed over: "
                L"%u not numbers below 1, %u too steady, %u never repeating, %u outside a pixel in every unit; the first that "
                L"repeats: %hs); the game's temporal_aa is kept meanwhile", find.candidates, kJitterFrames, find.notNumbers, find.steady,
                find.unrepeated, find.outOfPixel, nearest);
        }
        return;
    }
    taa.jitter = find;
    taa.remembered = find;
    taa.misses = 0;
    const uint32_t slot = find.index / kDumpFloats, at = find.index % kDumpFloats;
    LogLine(L"game camera offset found: source %u (root parameter %u) floats %u-%u (byte %u), repeats every %u frames, stored in "
        L"%hs (x %.1f, y %.1f pixels per unit), %u candidate pair(s); DLSS is given it from the next frame on, and DLSS takes the "
        L"place of the game's temporal_aa", slot, taa.parameter[slot], at, at + 1, at * 4, find.period, find.unit, double(find.scaleX),
        double(find.scaleY), find.candidates);
}

// One pending frame's constants into the history.
void PushConstantsLocked(Core& core, uint32_t entryIndex, uint32_t sceneWidth, uint32_t sceneHeight) noexcept
try
{
    const ConstantsPending& pending = core.pending[entryIndex];
    std::lock_guard taaLock(gTaaMutex);
    TaaState& taa = *gTaa;
    if (pending.generation != taa.generation) return;
    if (!taa.history)
    {
        taa.history = std::make_unique<ConstantsEntry[]>(kConstantsHistory);
        taa.rows = std::make_unique<float[]>(size_t(kJitterFrames) * kConstantFloats);
    }
    ConstantsEntry& entry = taa.history[pending.frame % kConstantsHistory];
    entry.frame = 0;
    std::fill(entry.values, entry.values + kConstantFloats, std::numeric_limits<float>::quiet_NaN());
    for (uint32_t slot = 0; slot < kDumpSlots; ++slot)
    {
        float* const to = entry.values + size_t(slot) * kDumpFloats;
        if (pending.count[slot]) std::memcpy(to, pending.values[slot], sizeof(uint32_t) * (std::min)(pending.count[slot], kDumpFloats));
        else if (pending.bytes[slot] && core.copyMapped)
            std::memcpy(to, core.copyMapped + ConstantsOffset(entryIndex, slot), (std::min)(pending.bytes[slot], kDumpBytes));
        taa.bytes[slot] = pending.count[slot] ? pending.count[slot] * 4 : pending.bytes[slot];
        taa.parameter[slot] = pending.parameter[slot];
    }
    entry.frame = pending.frame;
    ++taa.read;
    if (!taa.logged && InRowLocked(taa, entry.frame, kDumpFrames))
    {
        taa.logged = true;
        LogConstantsLocked(taa, entry.frame);
    }
    CheckJitterLocked(taa, entry, sceneWidth, sceneHeight);
}
catch (...) {}

// At EndFrame: this frame's copies wait for a fence after the feed's list; the ones the GPU finished go into the
// history, oldest first.
void ReadConstantsLocked(Core& core, uint32_t sceneWidth, uint32_t sceneHeight) noexcept
{
    if (!core.fence || !core.queue) return;
    bool unsignalled = false;
    for (const ConstantsPending& pending : core.pending) unsignalled = unsignalled || (pending.frame && !pending.fence);
    if (unsignalled && SUCCEEDED(core.queue->Signal(core.fence.Get(), core.fenceValue + 1)))
    {
        ++core.fenceValue;
        for (ConstantsPending& pending : core.pending)
            if (pending.frame && !pending.fence) pending.fence = core.fenceValue;
    }
    const uint64_t completed = core.fence->GetCompletedValue();
    if (completed == UINT64_MAX) return;
    for (;;)
    {
        uint32_t oldest = kConstantsInFlight;
        for (uint32_t index = 0; index < kConstantsInFlight; ++index)
        {
            const ConstantsPending& pending = core.pending[index];
            if (pending.frame && pending.fence && pending.fence <= completed && (oldest == kConstantsInFlight || pending.frame < core.pending[oldest].frame))
                oldest = index;
        }
        if (oldest == kConstantsInFlight) return;
        PushConstantsLocked(core, oldest, sceneWidth, sceneHeight);
        core.pending[oldest].frame = 0;
        core.pending[oldest].fence = 0;
    }
}

// At EndFrame, prefer a stable temporal pass traced from the actually
// presented image. Picture order is only a hint for learning without it.
void ChooseTaaLocked(TaaState& taa, uint64_t frame, graph::Id traced) noexcept
{
    if (taa.candidatesFrame != frame || !taa.candidateCount) return;
    const TaaState::Candidate* pick = &taa.candidates[0];
    for (uint32_t index = 1; index < taa.candidateCount; ++index) {
        const auto& candidate = taa.candidates[index];
        if (reinterpret_cast<graph::Id>(pick->pipeline) == traced) break;
        if (reinterpret_cast<graph::Id>(candidate.pipeline) == traced
            || candidate.pictureOrder > pick->pictureOrder) pick = &candidate;
    }
    if (taa.candidateCount > 1 && !taa.severalLogged)
    {
        taa.severalLogged = true;
        LogLine(L"%u passes were judged temporal anti-aliasing in one frame. Only the pass traced from Present "
            L"can be replaced (the others run as the game made them)", taa.candidateCount);
    }
    if (pick->pipeline == taa.chosen)
    {
        taa.challenger = nullptr;
        taa.streak = 0;
        return;
    }
    if (pick->pipeline == taa.challenger) ++taa.streak;
    else
    {
        taa.challenger = pick->pipeline;
        taa.streak = 1;
    }
    const bool vacant = !taa.chosen || taa.chosenSeen + 1 < frame;
    if (reinterpret_cast<graph::Id>(pick->pipeline) != traced && taa.streak < (vacant ? 2u : 8u)) return;
    taa.chosen = pick->pipeline;
    taa.chosenSeen = frame;
    taa.challenger = nullptr;
    taa.streak = 0;
    if (taa.choices++ < 8)
        LogLine(L"game temporal_aa: the pass of pipeline %p is the game's anti-aliasing pass from now on (%u candidate(s) this frame)",
            taa.chosen, taa.candidateCount);
}

void FillLocked(Core& core, live::SceneCapture& out) noexcept
{
    if (core.layerTarget && core.layerTarget == core.displayed && core.layerCopy
        && !core.stats.unseen && core.layerTicket.queue == core.reader
        && core.ordering.Ordered(core.reader,core.layerTicket) && core.ordering.Finished(core.ordering.Snapshot(core.reader)))
        out.beforeUi = core.layerCopy.Get();
    for (const Tracked& target : core.tracked)
    {
        if (target.dead || !target.draws || !live_policy::SceneSized(target.view.Width(), target.view.Height(), core.outputWidth, core.outputHeight)) continue;
        if (target.view.kind == Kind::eDepth) ++out.depthTargets;
        else ++out.velocityCandidates;
    }
    const Pick& depth = core.depth;
    if (depth.key && depth.copy && depth.copyKey == depth.key)
    {
        out.depth = depth.copy.Get();
        out.depthRead = live_policy::DepthReadFormat(depth.copyFormat);
        out.depthWidth = depth.copyRegion.width;
        out.depthHeight = depth.copyRegion.height;
        out.depthLeft = depth.copyRegion.x;
        out.depthTop = depth.copyRegion.y;
        out.depthFresh = depth.copied;
        out.depthKey = depth.key;
        out.depthDraws = depth.copyDraws;
        // What the draws the copy holds were really recorded with, whatever SetJitter was given since.
        out.jittered = depth.copyMoved;
        out.jitterMixed = depth.copyMixed;
        if (depth.copyMoved) UnpackJitter(depth.copyJitter, out.jitterX, out.jitterY);
        out.reversedKnown = depth.copyDirection.known;
        out.reversed = depth.copyDirection.reversed;
    }
    const Pick& velocity = core.velocity;
    if (velocity.key && velocity.copy && velocity.copyKey == velocity.key)
    {
        out.velocity = velocity.copy.Get();
        out.velocityFormat = velocity.copyFormat;
        out.velocityWidth = velocity.copyRegion.width;
        out.velocityHeight = velocity.copyRegion.height;
        out.velocityLeft = velocity.copyRegion.x;
        out.velocityTop = velocity.copyRegion.y;
        out.velocityFresh = velocity.copied;
        out.velocityKey = velocity.key;
        out.velocityDraws = velocity.copyDraws;
    }
    const auto other = [&](const Pick& pick, bool motion, live::CandidateCapture& candidate) {
        if (!pick.key || pick.key != pick.copyKey || !pick.copy || !pick.copied || pick.copyMixed) return;
        const Tracked* t = FindTrackedLocked(core,pick.key);
        if (!t || t->dead || (!motion && !pick.copyDirection.known)) return;
        candidate = {pick.copy.Get(),pick.key,pick.copyRegion.width,pick.copyRegion.height,
            motion ? pick.copyFormat : live_policy::DepthReadFormat(pick.copyFormat), pick.copyDirection.reversed,
            pick.copyRegion.x,pick.copyRegion.y};
    };
    other(core.otherDepth,false,out.otherDepth);
    other(core.otherVelocity,true,out.otherVelocity);
}

// Under gAttachMutex. Whatever the GPU, or a list not yet run, may still use waits for the queue; if the queue does
// not answer in time it is parked for good rather than freed. Everything else goes, so the device isn't kept alive by
// objects of ours.
void DetachHeld()
{
    // mipbias.1: samplers the game makes or copies from here on carry their own bias, until the feed sets one again.
    gMipBiasCenti.store(0, std::memory_order_release);
    Core* const held = gCore;
    if (!held) return;
    Core& core = *held;
    gActive.store(false, std::memory_order_release);
    gFirstPending.store(false, std::memory_order_release);
    gPresentThread.store(0, std::memory_order_release);
    gFeedList.store(nullptr, std::memory_order_release);
    {
        // The jitter is the feed's to ask for again, with a chain attached again. A list that holds moved viewports
        // now keeps the gate up until it has the game's own back.
        std::lock_guard lock(gJitterMutex);
        StoreJitterLocked(0);
    }
    gSceneDepth.store(0, std::memory_order_release);
    // gamecam.1: the camera's place is the device's root signatures': found again on the next.
    if (gCamera)
    {
        std::lock_guard cameraLock(gCameraMutex);
        ResetCameraLocked(*gCamera);
    }
    // The game's anti-aliasing pass (d3d12taa.1): nothing judged or taken until the feed asks again.
    gEffects.store(0, std::memory_order_release);
    gTaaEvent.store(false, std::memory_order_release);
    {
        SrwExclusive guard(gPicksLock);
        gDepthShape = PickShape{};
        gVelocityShape = PickShape{};
        gTracedLayout = gTracedPipeline = 0;
    }
    if (gTaa)
    {
        std::lock_guard taaLock(gTaaMutex);
        gTaa->current = TaaFrame{};
        gTaa->jitter = live_policy::GameJitterFind{};
        gTaa->misses = 0;
        gTaa->candidateCount = 0;
        gTaa->chosen = gTaa->challenger = nullptr;
        gTaa->sampledPipeline = nullptr;
        gTaa->streak = 0;
    }
    InsideScope inside;
    {
        std::lock_guard lock(core.mutex);
        if (!core.attached) return;
        core.attached = false;
        gDevice.store(nullptr, std::memory_order_release);
        gQueue.store(nullptr, std::memory_order_release);
        for (Pick* const pick : {&core.depth, &core.velocity, &core.otherDepth, &core.otherVelocity})
        {
            RetireLocked(core, std::move(pick->held));
            RetireLocked(core, std::move(pick->copy));
            *pick = Pick{};
        }
        RetireLocked(core,std::move(core.layerCopy));
        core.copyMapped = nullptr;
        RetireLocked(core, std::move(core.copyBuffer));
        RetireLocked(core, std::move(core.copyReadback));
        for (ConstantsPending& pending : core.pending)
        {
            pending.frame = 0;
            pending.fence = 0;
        }
    }
    // The fence, the queue and the retired list change only under gAttachMutex once nothing is attached.
    bool quiet = true;
    if (!core.retired.empty())
    {
        quiet = core.fence && core.queue && core.fenceEvent && SUCCEEDED(core.queue->Signal(core.fence.Get(), core.fenceValue + 1));
        if (quiet)
        {
            ++core.fenceValue;
            quiet = d3d12_fence::Wait(core.fence.Get(), core.fenceValue, core.fenceEvent, kFenceWaitMs);
        }
    }
    std::vector<ComPtr<IUnknown>> released;
    {
        std::lock_guard lock(core.mutex);
        for (Retired& retired : core.retired)
        {
            if (quiet) released.emplace_back(std::move(retired.object));
            else core.parked.emplace_back(std::move(retired.object));
        }
        core.retired.clear();
        if (quiet)
        {
            released.emplace_back(std::move(core.fence));
            if (core.fenceEvent) CloseHandle(core.fenceEvent);
            released.emplace_back(std::move(core.copyRoot));
            released.emplace_back(std::move(core.copyPipeline));
        }
        else
        {
            if (core.fence) core.parked.emplace_back(std::move(core.fence));   // its event stays with it
            if (core.copyRoot) core.parked.emplace_back(std::move(core.copyRoot));
            if (core.copyPipeline) core.parked.emplace_back(std::move(core.copyPipeline));
        }
        core.copyRoot.Reset();
        core.copyPipeline.Reset();
        core.copyFailed = false;
        const auto drop = [&](auto& object) {
            if (object) { if (quiet) released.emplace_back(std::move(object)); else core.parked.emplace_back(std::move(object)); }
            object.Reset();
        };
        drop(core.readRoot);
        drop(core.readPipeline);
        drop(core.readColors);
        drop(core.readHeap);
        core.readFailed = false;
        core.fence.Reset();
        core.fenceEvent = nullptr;
        core.fenceValue = 0;
        for (auto& item : core.timelines) if (item) released.emplace_back(std::move(item));
        for (auto& item : core.queues) if (item) released.emplace_back(std::move(item));
        core.ordering.Reset();
        core.traced.clear();
        core.reader = order::kInvalid;
        released.emplace_back(std::move(core.queue));
        released.emplace_back(std::move(core.device));
        core.queue.Reset();
        core.device.Reset();
        core.tracked.clear();
        core.graph = {};
        core.displayed = 0;
        ForgetOutputs(core);
        core.depthPicker = live_policy::DepthPicker{};
        core.velocityPicker = VelocityPicker{};
        core.stats = FrameStats{};
        core.shown = Shown{};
        core.captureOpen = false;
    }
    if (!quiet) LogLine(L"detached; the queue did not finish in %u ms, so the copies still in use are kept", unsigned(kFenceWaitMs));
    else LogLine(L"detached");
}
}

void OnDevice(IUnknown* device) noexcept
try
{
    if (!device) return;
#if !defined(MFG_SCENEFEED_TESTING)
    if (single_overlay::native::InsideLoader()) return;
#endif
    if (!live::Wanted()) return;
    std::lock_guard attach(gAttachMutex);
    if (gRefused || gHooksPlaced) return;
    ComPtr<ID3D12Device> d3d;
    if (!Native(device, d3d)) return;
    PlaceHooks(d3d.Get());
}
catch (...) {}

bool Attach(IDXGISwapChain* chain, ID3D12CommandQueue* queue, uint32_t width, uint32_t height) noexcept
try
{
    if (!chain || !queue || !width || !height) return false;
    std::lock_guard attach(gAttachMutex);
    DetachHeld();   // one chain at a time: a new one replaces the one observed
    if (gRefused || RefuseIfAntiCheat()) return false;

    ComPtr<ID3D12CommandQueue> nativeQueue;
    ComPtr<ID3D12Device> reported, device;
    if (!Native(queue, nativeQueue) || FAILED(nativeQueue->GetDevice(IID_PPV_ARGS(&reported))) || !reported || !Native(reported.Get(), device))
    {
        if (Once(kOnceQueue)) LogLine(L"not attached: no ID3D12CommandQueue and device behind the swap chain");
        return false;
    }
    if (!gHooksPlaced)
    {
#if !defined(MFG_SCENEFEED_TESTING)
        if (single_overlay::native::InsideLoader())
        {
            if (Once(kOnceLoader)) LogLine(L"not attached: the hooks are not placed and this call holds the loader lock");
            return false;
        }
#endif
        if (Once(kOnceLate)) LogLine(L"no device was seen being created; hooks go in now and views made before this are unknown");
        if (!PlaceHooks(device.Get())) return false;
    }

    Core& core = *gCore;
    ComPtr<ID3D12Fence> fence;
    const HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence)
    {
        if (fenceEvent) CloseHandle(fenceEvent);
        if (Once(kOnceObjects)) LogLine(L"not attached: can't create its fence");
        return false;
    }
    gRtvIncrement.store(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV), std::memory_order_relaxed);
    gViewIncrement.store(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), std::memory_order_relaxed);
    {
        std::lock_guard lock(core.mutex);
        core.device = device;
        core.queue = nativeQueue;
        core.ordering.Reset();
        core.traced.clear();
        core.reader = Identity(core.queues, core.queue.Get(), true);
        core.fence = fence;
        core.fenceEvent = fenceEvent;
        core.fenceValue = 0;
        core.orderNoted = 0;
        core.orderNotes = core.fenceNotes = 0;
        core.outputWidth = width;
        core.outputHeight = height;
        core.frame = 1;
        core.tracked.clear();
        core.graph = {};
        core.displayed = 0;
        ForgetOutputs(core);
        core.depthPicker = live_policy::DepthPicker{};
        core.velocityPicker = VelocityPicker{};
        core.depth = Pick{};
        core.velocity = Pick{};
        core.otherDepth = Pick{};
        core.otherVelocity = Pick{};
        core.stats = FrameStats{};
        core.shown = Shown{};
        core.captureOpen = false;
        core.attached = true;
        gDevice.store(device.Get(), std::memory_order_release);
        gQueue.store(nativeQueue.Get(), std::memory_order_release);
    }
    // Lists that were reset before this moment were not seen recording, and their epoch says so.
    gEpoch.fetch_add(1, std::memory_order_acq_rel);
    gFeedList.store(nullptr, std::memory_order_release);
    gPresentThread.store(0, std::memory_order_release);
    gFirstPending.store(true, std::memory_order_release);
    gActive.store(true, std::memory_order_release);
    LogLine(L"attached: output %ux%u", width, height);
    return true;
}
catch (...) { return false; }

void Detach() noexcept
try
{
    std::lock_guard attach(gAttachMutex);
    DetachHeld();
}
catch (...) {}

bool UseQueue(ID3D12CommandQueue* queue) noexcept
try
{
    if (!queue || !gActive.load(std::memory_order_acquire)) return false;
    ComPtr<ID3D12CommandQueue> native;
    ComPtr<ID3D12Device> owner, device;
    if (!Native(queue, native) || FAILED(native->GetDevice(IID_PPV_ARGS(&owner))) || !owner
        || !Native(owner.Get(), device)) return false;
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    if (!core.attached || device.Get() != core.device.Get()) return false;
    if (core.queue.Get() != native.Get()) {
        core.reader = Identity(core.queues, native.Get(), true);
        core.graph = {};
        core.displayed = 0;
        ForgetOutputs(core);
        SrwExclusive guard(gPicksLock);
        gTracedLayout = gTracedPipeline = 0;
    }
    core.queue = native;
    gQueue.store(core.queue.Get(), std::memory_order_release);
    return true;
}
catch (...) { return false; }

void Resized(uint32_t width, uint32_t height) noexcept
try
{
    if (!width || !height || !gActive.load(std::memory_order_acquire)) return;
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    if (!core.attached) return;
    if (core.outputWidth != width || core.outputHeight != height) {
        core.graph = {};
        core.displayed = 0;
        ForgetOutputs(core);
        SrwExclusive guard(gPicksLock);
        gTracedLayout = gTracedPipeline = 0;
    }
    core.outputWidth = width;
    core.outputHeight = height;
}
catch (...) {}

bool Attached() noexcept
{
    return gActive.load(std::memory_order_acquire);
}

void PresentedTexture(ID3D12Resource* target) noexcept
try
{
    if (!gActive.load(std::memory_order_acquire)) return;
    ComPtr<ID3D12Resource> native;
    if (target && !Native(target, native)) return;
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    if (core.attached) {
        core.displayed = reinterpret_cast<uintptr_t>(native.Get());
        if (native && !IsOutput(native.Get()))
            gOutputs[core.nextDisplay++ % std::size(gOutputs)].store(native.Get(),std::memory_order_relaxed);
    }
}
catch (...) {}

void DepthAudit(uint64_t key) noexcept
try
{
    if (!gActive.load(std::memory_order_acquire)) return;
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    if (core.attached && key && (core.depth.key == key || core.otherDepth.key == key)) core.graph.feedback.Depth(key,core.frame);
}
catch (...) {}

void MotionAudit(uint64_t key, bool accepted) noexcept
try
{
    if (!gActive.load(std::memory_order_acquire)) return;
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    if (core.attached) core.graph.feedback.Observe(key, accepted, core.frame);
}
catch (...) {}

uint64_t PassLayout() noexcept
{
    SrwShared guard(gPicksLock);
    return gTracedPipeline ? gTracedLayout : 0;
}

bool Capture(ID3D12GraphicsCommandList* list, live::SceneCapture& out) noexcept
try
{
    out = live::SceneCapture{};
    if (!list || !gActive.load(std::memory_order_acquire)) return false;
    Core& core = *gCore;
    InsideScope inside;   // what is recorded here is ours, not the game's
    ComPtr<ID3D12GraphicsCommandList> nativeList;
    ComPtr<ID3D12Device> reported, listDevice;
    if (!Native(list, nativeList)) nativeList.Reset();
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&reported))) || !reported || !Native(reported.Get(), listDevice)) listDevice.Reset();

    std::lock_guard lock(core.mutex);
    if (!core.attached) return false;
    gFeedList.store(nativeList.Get(), std::memory_order_release);
    gPresentThread.store(GetCurrentThreadId(), std::memory_order_release);
    const bool depth = CopyPickLocked(core, core.depth, Kind::eDepth, list, listDevice.Get());
    const bool velocity = CopyPickLocked(core, core.velocity, Kind::eVelocity, list, listDevice.Get());
    if (depth && core.otherDepth.key) CopyPickLocked(core,core.otherDepth,Kind::eDepth,list,listDevice.Get());
    if (velocity && core.otherVelocity.key) CopyPickLocked(core,core.otherVelocity,Kind::eVelocity,list,listDevice.Get());
    core.captureOpen = depth || velocity;
    // This frame's anti-aliasing pass (d3d12taa.1): its constants on their way back, and what became of it.
    TaaFrame taa;
    {
        std::lock_guard taaLock(gTaaMutex);
        if (gTaa && gTaa->current.found && gTaa->current.frame == gRecordFrame.load(std::memory_order_acquire)) taa = gTaa->current;
    }
    if (listDevice && listDevice.Get() == core.device.Get()) RecordConstantsLocked(core, list, taa);
    FillLocked(core, out);
    // gamecam.1: the game's camera at this frame's depth draws against the frame before's.
    CaptureCamera(out);
    out.taaKept = taa.found && taa.kept;
    out.taaLeftOut = taa.found && taa.leftOut;
    out.taaWidth = taa.width;
    out.taaHeight = taa.height;
    out.taaOutputWidth = taa.outputWidth;
    out.taaOutputHeight = taa.outputHeight;
    if (out.taaLeftOut)
    {
        out.gameJitterX = taa.jitterX;
        out.gameJitterY = taa.jitterY;
    }
    out.gameJitterPeriod = taa.period;
    return out.depth || out.velocity;
}
catch (...)
{
    out = live::SceneCapture{};
    return false;
}

void EndFrame() noexcept
try
{
    if (!gActive.load(std::memory_order_acquire)) return;
    Core& core = *gCore;
    InsideScope inside;
    graph::Id traced = 0;
    std::vector<ComPtr<ID3D12Resource>> finished;   // released after the lock
    {
        std::lock_guard lock(core.mutex);
        if (!core.attached) return;
        SnapshotLocked(core);
        UpdatePicksLocked(core);
        ProbePicksLocked(core);
        gSceneDepth.store(core.depth.key, std::memory_order_release);   // whose draws the next frame's lists move
        // The game's anti-aliasing pass (d3d12taa.1): the picks its next passes are judged by, and its constants back.
        uint32_t sceneWidth = 0, sceneHeight = 0;
        PublishPicksLocked(core, sceneWidth, sceneHeight);
        if (core.graph.Layout() && core.graph.Motion() == core.velocity.key && core.graph.DepthFits(core.depth.key))
            traced = core.graph.last.pipeline;
        ReadConstantsLocked(core, sceneWidth, sceneHeight);
        for (Tracked& target : core.tracked)
        {
            target.kept = {};
            target.draws = target.clears = 0;
            Emptied(target);
        }
        const uint64_t depthKey = core.depth.key, velocityKey = core.velocity.key, frame = core.frame;
        core.tracked.erase(std::remove_if(core.tracked.begin(), core.tracked.end(), [=](const Tracked& target) {
            return target.dead || (target.view.key != depthKey && target.view.key != velocityKey && target.lastFrame + kForgetFrames < frame);
        }), core.tracked.end());
        core.layerTarget = 0;
        core.stats = FrameStats{};
        core.depth.copied = core.velocity.copied = false;
        core.otherDepth.copied = core.otherVelocity.copied = false;
        core.depth.why = core.velocity.why = Skip::eNoCapture;
        core.captureOpen = false;
        ++core.frame;
        CollectRetiredLocked(core, finished);
    }
    // Which pass is the game's anti-aliasing pass; what the game's lists record from here on is the next frame's
    // (d3d12taa.1).
    if (gTaa)
    {
        std::lock_guard taaLock(gTaaMutex);
        ChooseTaaLocked(*gTaa, gRecordFrame.load(std::memory_order_acquire), traced);
    }
    gRecordFrame.fetch_add(1, std::memory_order_acq_rel);
    gPresentThread.store(0, std::memory_order_release);
    gFirstPending.store(true, std::memory_order_release);
}
catch (...) {}

void SetUpscalerHandler(game_inputs::CallHandler handler) noexcept
{
    gUpscalerHandler.store(handler, std::memory_order_release);
}

void SetTaaHandler(TaaHandler handler) noexcept
{
    gTaaHandler.store(handler, std::memory_order_release);
}

void SetGameEffects(bool watch, bool leaveOutTaa) noexcept
{
    // Only while a chain is attached, with every hook the passes need in place.
    const bool can = watch && gActive.load(std::memory_order_acquire) && gTaaHooked.load(std::memory_order_acquire);
    if (watch && !can && gActive.load(std::memory_order_acquire) && Once(kOnceWatch))
        LogLine(L"the game's passes are not judged: the anti-aliasing pass's hooks are not placed (DLSS runs on the finished frame)");
    gEffects.store(can ? (kEffectsWatch | (leaveOutTaa ? kEffectsTaa : 0u)) : 0u, std::memory_order_release);
}

void SetTaaEvent(bool on) noexcept
{
    gTaaEvent.store(on, std::memory_order_release);
}

void SetCameraRead(bool on) noexcept
{
    gCameraRead.store(on, std::memory_order_release);
}

void SetCameraTrusted(bool trusted) noexcept
{
    gCameraTrusted.store(trusted, std::memory_order_release);
}

void DescribeCamera(char* text, size_t count) noexcept
try
{
    if (!text || !count) return;
    snprintf(text, count, "scene_camera=off");
    if (!gCamera) return;
    size_t mapped = 0;
    AcquireSRWLockShared(&gMappedLock);
    mapped = gMapped ? gMapped->size() : 0;
    ReleaseSRWLockShared(&gMappedLock);
    std::lock_guard lock(gCameraMutex);
    const CameraState& c = *gCamera;
    const char* const source = c.place.source == CameraSource::eRootBuffer ? "root_cbv"
        : c.place.source == CameraSource::eTableBuffer ? "table_cbv" : "root_constants";
    snprintf(text, count,
        "scene_camera d3d12 switch=%d map_hooks=%d mapped=%zu place=%s source=%s parameter=%u slot=%u offset=%u packing=%s looks=%llu "
        "reads=%llu frames=%llu cameras=%llu several=%llu refused=%llu unreadable=%llu searches=%llu identified=%llu lost=%llu "
        "taa_jitter=%llu missing=%u reports=%u jitter=(%.3f, %.3f) fov=%.2f pixels=%.3f",
        gCameraRead.load(std::memory_order_relaxed) ? 1 : 0, gMapHooked.load(std::memory_order_relaxed) ? 1 : 0, mapped,
        c.place.found ? "found" : "searching", source, c.place.parameter, c.place.slot, c.place.offset,
        c.place.columns ? "columns" : "rows", static_cast<unsigned long long>(c.looks), static_cast<unsigned long long>(c.reads),
        static_cast<unsigned long long>(c.frames), static_cast<unsigned long long>(c.cameras),
        static_cast<unsigned long long>(c.several), static_cast<unsigned long long>(c.refused),
        static_cast<unsigned long long>(c.unreadable), static_cast<unsigned long long>(c.searches),
        static_cast<unsigned long long>(c.identified), static_cast<unsigned long long>(c.lost),
        static_cast<unsigned long long>(c.taaJitters), c.missFrames, c.reports, double(c.last.jitterX), double(c.last.jitterY),
        live_policy::CameraFovDegrees(c.last), c.last.pixelShape);
}
catch (...) {}

namespace
{
void WatchDeviceCreationIn(const wchar_t* runtime) noexcept
try
{
    static std::atomic<bool> tried{false};
    if (tried.load(std::memory_order_acquire)) return;
#if !defined(MFG_SCENEFEED_TESTING)
    if (single_overlay::native::InsideLoader()) return;
#endif
    // An engine can enumerate adapters first for its settings menu, before it loads D3D12.
    // Leave the one attempt available for the next enumeration. Never load the runtime for the game.
    HMODULE d3d12 = nullptr;
    if (!GetModuleHandleExW(0, runtime, &d3d12)) return;
    struct ModuleRef
    {
        HMODULE module;
        ~ModuleRef() { FreeLibrary(module); }
    } hold{d3d12}; // keeps the export alive through pinning, released outside gAttachMutex
    std::lock_guard attach(gAttachMutex);
    if (tried.exchange(true, std::memory_order_acq_rel) || gHooksPlaced || gRefused || RefuseIfAntiCheat()) return;
    void* const target = reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice"));
    if (!target || !Pinned(target))
    {
        LogLine(L"D3D12CreateDevice is not watched: d3d12.dll has no such entry in a loaded image");
        return;
    }
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) return;
    void* trampoline = nullptr;
    const MH_STATUS created = MH_CreateHook(target, reinterpret_cast<void*>(&HookCreateDevice), &trampoline);
    if (created != MH_OK || !trampoline)
    {
        LogLine(L"D3D12CreateDevice is not watched (MinHook status %d)", int(created));
        return;
    }
    gCreateDevice.store(reinterpret_cast<CreateDeviceFn>(trampoline), std::memory_order_release);
    const MH_STATUS enabled = MH_EnableHook(target);
    if (enabled != MH_OK)
    {
        MH_RemoveHook(target);
        gCreateDevice.store(nullptr, std::memory_order_release);
        LogLine(L"D3D12CreateDevice is not watched (MinHook status %d)", int(enabled));
        return;
    }
    LogLine(L"D3D12CreateDevice is watched: the hooks go in when the game makes its device, before its root signatures and pipelines");
}
catch (...) {}
}

void WatchDeviceCreation() noexcept
{
    const DWORD error = GetLastError();
    WatchDeviceCreationIn(L"d3d12.dll");
    SetLastError(error);
}

void SetJitter(float x, float y) noexcept
try
{
    // Less than half a pixel each way is a sub-pixel offset. Anything else is refused, and refused is off.
    const bool valid = std::isfinite(x) && std::isfinite(y) && std::fabs(x) < 0.5f && std::fabs(y) < 0.5f;
    if (!valid && Once(kOnceJitterRange)) LogLine(L"a jitter of (%.3f, %.3f) pixels is not a sub-pixel offset: left off (said once)", x, y);
    // -0 is 0 here: (0, 0) has to be the word that means off.
    uint64_t jitter = valid ? PackJitter(x == 0.0f ? 0.0f : x, y == 0.0f ? 0.0f : y) : 0;
    std::lock_guard lock(gJitterMutex);
    // No chain, no offset: Detach turned it off, and it stays off until the feed asks again with a chain attached.
    if (jitter && !gActive.load(std::memory_order_acquire)) jitter = 0;
    if (jitter && !JitterHooked())
    {
        jitter = 0;
        if (Once(kOnceJitterHooks)) LogLine(L"jitter stays off: its hooks could not be placed");
    }
    StoreJitterLocked(jitter);
}
catch (...) {}

void SetMipBias(int32_t centi) noexcept
{
    // Nothing takes a bias without a chain or without the samplers' hooks.
    if (!gActive.load(std::memory_order_acquire) || !gSamplerHooks.load(std::memory_order_acquire)) centi = 0;
    const int32_t was = gMipBiasCenti.exchange(centi, std::memory_order_acq_rel);
    if (was == centi) return;
    char now[16]{}, before[16]{};
    mip_bias::CentiText(centi, now, sizeof(now));
    mip_bias::CentiText(was, before, sizeof(before));
    LogLine(L"mip bias %hs (was %hs): samplers the game makes, and copies of ones it made, carry it from now on; descriptors already "
        L"in place keep theirs", now, before);
}

bool MipBiasHooked() noexcept
{
    return gSamplerHooks.load(std::memory_order_acquire);
}

void DescribeMipBias(char* text, size_t count) noexcept
try
{
    if (!text || !count) return;
    char centi[16]{};
    mip_bias::CentiText(gMipBiasCenti.load(std::memory_order_acquire), centi, sizeof(centi));
    SamplerSlots* const table = gSamplerSlots;
    if (!table) {
        snprintf(text, count, "mip_bias=%s hooked=%d no samplers yet", centi, int(MipBiasHooked()));
        return;
    }
    using mip_bias::Verdict;
    SrwShared guard(table->lock);
    const auto verdicts = [&](Verdict verdict) { return static_cast<unsigned long long>(table->verdicts[size_t(verdict)]); };
    snprintf(text, count, "mip_bias=%s hooked=%d kept=%zu made: material=%llu with_bias=%llu left: unknown_shape=%llu comparison=%llu "
        "min_max=%llu point=%llu no_mips=%llu clamped=%llu unnormalized=%llu | copies=%llu written_again=%llu full=%llu",
        centi, int(MipBiasHooked()), table->slots.size(), verdicts(Verdict::eBias), static_cast<unsigned long long>(table->madeBiased),
        verdicts(Verdict::eUnknown), verdicts(Verdict::eComparison), verdicts(Verdict::eMinMax), verdicts(Verdict::ePoint),
        verdicts(Verdict::eNoMips), verdicts(Verdict::eClamped), verdicts(Verdict::eUnnormalized),
        static_cast<unsigned long long>(table->copies), static_cast<unsigned long long>(table->rewritten.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(table->full));
}
catch (...) {}

void Describe(char* text, size_t count) noexcept
try
{
    if (!text || !count) return;
    text[0] = '\0';
    if (!gActive.load(std::memory_order_acquire))
    {
        std::snprintf(text, count, "d3d12 detached");
        return;
    }
    Shown shown;
    uint32_t width = 0, height = 0;
    {
        Core& core = *gCore;
        std::lock_guard lock(core.mutex);
        shown = core.shown;
        width = core.outputWidth;
        height = core.outputHeight;
    }
    if (!shown.valid)
    {
        std::snprintf(text, count, "d3d12 attached %ux%u, no frame yet", width, height);
        return;
    }
    char depthFormat[24]{}, velocityFormat[24]{}, depthState[32]{}, velocityState[32]{}, other[40]{};
    FormatText(shown.depthFormat, depthFormat, sizeof(depthFormat));
    FormatText(shown.velocityFormat, velocityFormat, sizeof(velocityFormat));
    if (shown.depthStateKnown) std::snprintf(depthState, sizeof(depthState), "0x%X", shown.depthState);
    else std::snprintf(depthState, sizeof(depthState), "?%s", shown.depthKey ? SkipName(shown.depthStateWhy) : "");
    if (shown.velocityStateKnown) std::snprintf(velocityState, sizeof(velocityState), "0x%X", shown.velocityState);
    else std::snprintf(velocityState, sizeof(velocityState), "?%s", shown.velocityKey ? SkipName(shown.velocityStateWhy) : "");
    // The busiest depth target that is not the size of the scene: where the scene's depth is when nothing is picked.
    const OtherDepth* busiest = nullptr;
    for (const OtherDepth& candidate : shown.stats.other)
        if (candidate.key && (!busiest || candidate.draws > busiest->draws)) busiest = &candidate;
    if (busiest) std::snprintf(other, sizeof(other), "%ux%u:%u", busiest->width, busiest->height, busiest->draws);
    else std::snprintf(other, sizeof(other), "-");
    // The jitter as it reached the frame: how often moved viewports went onto its lists, and what the draws into the
    // depth pick were moved by (0,0: none of them was).
    float jitterX = 0.0f, jitterY = 0.0f;
    if (shown.jittered) UnpackJitter(shown.jitter, jitterX, jitterY);
    std::snprintf(text, count,
        "d3d12 out=%ux%u depth=%u pick=#%llu %s %ux%u draws=%u clears=%u tail=%u state=%s rev=%s vel=%u pick=#%llu %s draws=%u state=%s "
        "skip=%s/%s lists=%u unseen=%u enh=%u nodsv=%u race=%u other=%s jit=%u@%.3f,%.3f%s",
        shown.outputWidth, shown.outputHeight, shown.depthTargets, static_cast<unsigned long long>(shown.depthKey), depthFormat, shown.depthWidth,
        shown.depthHeight, shown.depthDraws, shown.depthClears, shown.depthTail, depthState, !shown.reversedKnown ? "?" : shown.reversed ? "1" : "0",
        shown.velocityCandidates, static_cast<unsigned long long>(shown.velocityKey), velocityFormat, shown.velocityDraws, velocityState,
        SkipName(shown.depthSkip), SkipName(shown.velocitySkip), shown.stats.lists, shown.stats.unseen, shown.stats.enhancedBarriers,
        shown.stats.unknownDepthDraws, shown.stats.races, other, shown.stats.jitterMoves, double(jitterX), double(jitterY),
        shown.jitterMixed ? ",mixed" : "");
    // The game's anti-aliasing pass (d3d12taa.1): found / DLSS in its place / left out / kept / kept while DLSS warms
    // up; passes judged / reading the vectors / with a root signature not known; the camera offset's period.
    uint64_t seen = 0, events = 0, left = 0, kept = 0, warming = 0;
    uint32_t period = 0;
    if (gTaa)
    {
        std::lock_guard taaLock(gTaaMutex);
        seen = gTaa->seen;
        events = gTaa->events;
        left = gTaa->left;
        kept = gTaa->kept;
        warming = gTaa->warming;
        period = gTaa->jitter.found ? gTaa->jitter.period : 0;
    }
    const size_t used = std::strlen(text);
    if (used + 1 < count)
        std::snprintf(text + used, count - used, " calls=%u/%u alias=%u/%u queue=%d/%d read=0x%X/%d fences=%u/%u taa=%llu/%llu/%llu/%llu/%llu passes=%llu/%llu/%llu jit_period=%u watch=%u event=%d",
            shown.stats.overlaps, shown.stats.crossed, shown.stats.aliases, shown.stats.aliasLosses, shown.depthQueue, shown.reader,
            shown.depthReaders, shown.depthAhead, shown.fencesRefused, shown.fencesKnown,
            static_cast<unsigned long long>(seen), static_cast<unsigned long long>(events), static_cast<unsigned long long>(left),
            static_cast<unsigned long long>(kept), static_cast<unsigned long long>(warming),
            static_cast<unsigned long long>(gPassesJudged.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(gPassesTouching.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(gPassesUnknownRoot.load(std::memory_order_relaxed)), period,
            gEffects.load(std::memory_order_relaxed), int(gTaaEvent.load(std::memory_order_relaxed)));
}
catch (...) {}

#if defined(MFG_SCENEFEED_TESTING)
namespace testing
{
void WatchBeforeRuntime() noexcept
{
    WatchDeviceCreationIn(L"scenefeed-test-absent-d3d12.dll");
}

bool HooksPlaced() noexcept
{
    std::lock_guard attach(gAttachMutex);
    return gHooksPlaced;
}

bool Force(ID3D12Device* device) noexcept
try
{
    if (!device) return false;
    std::lock_guard attach(gAttachMutex);
    return PlaceHooks(device);
}
catch (...) { return false; }

bool Reflected(ID3D12PipelineState* pipeline, bool compute) noexcept
{
    const PipelineInfo* info = FindPipeline(pipeline);
    return info && info->reflected && info->compute == compute;
}

void ObserveStream(ID3D12PipelineState* pipeline, const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept
{
    OnStreamMade(pipeline, desc);
}

TracedPasses Traced() noexcept
{
    if (!gCore) return {};
    std::lock_guard lock(gCore->mutex);
    return {gCore->graph.last.temporal, gCore->graph.last.others};
}

// Back to "hooks placed, nothing seen": the hooks stay, as they do in a game.
void Reset() noexcept
try
{
    std::lock_guard attach(gAttachMutex);
    DetachHeld();
    if (!gCore) return;
    Core& core = *gCore;
    for (ViewShard& shard : core.views)
    {
        SrwExclusive guard(shard.lock);
        shard.views.clear();
    }
    gViewGeneration.fetch_add(1, std::memory_order_acq_rel);
    for (std::atomic<uint64_t>& word : gBloom) word.store(0, std::memory_order_relaxed);
    gLogged.store(0, std::memory_order_relaxed);
    for (std::atomic<uint32_t>& logged : gSkipsLogged) logged.store(0, std::memory_order_relaxed);
    // The anti-aliasing pass's tables (d3d12taa.1); the root signatures and pipelines made stay known, as the hooks do.
    core.bindings.Reset();
    for (size_t index = 0; index < kWriteSlots; ++index) {
        SrwExclusive guard(core.writes[index].lock);
        core.writes[index].resource = 0;
    }
    gPassesJudged.store(0, std::memory_order_relaxed);
    gPassesTouching.store(0, std::memory_order_relaxed);
    gPassesUnknownRoot.store(0, std::memory_order_relaxed);
    gTaaHandler.store(nullptr, std::memory_order_release);
    gUpscalerHandler.store(nullptr, std::memory_order_release);
    if (gTaa)
    {
        std::lock_guard taaLock(gTaaMutex);
        TaaState& taa = *gTaa;
        taa.current = TaaFrame{};
        taa.jitter = live_policy::GameJitterFind{};
        taa.misses = taa.losses = taa.gaps = 0;
        taa.read = taa.seen = taa.left = taa.events = taa.kept = taa.warming = 0;
        taa.logged = taa.searchLogged = taa.severalLogged = false;
        taa.outcomes = taa.traces = taa.streak = taa.choices = taa.candidateCount = 0;
        taa.chosen = taa.challenger = nullptr;
        taa.sampledPipeline = nullptr;
        if (taa.history)
            for (uint32_t index = 0; index < kConstantsHistory; ++index) taa.history[index].frame = 0;
    }
    std::lock_guard lock(core.mutex);
    core.registry.clear();
    core.pickLogs = 0;
}
catch (...) {}
}
#endif
}
