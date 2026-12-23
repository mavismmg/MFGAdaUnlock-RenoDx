// SceneFeed live, the DirectX 11 observer (live_d3d11.h).
//
// The hooks sit on the immediate context's function bodies, so a wrapper layer above the native context changes
// nothing. A draw hook only adds to one counter. Everything else happens where the output merger's targets change,
// where a depth target is cleared or discarded, and at Present:
//   - the counter is handed to the targets that were bound while it ran;
//   - a depth target's write segment ends at a clear or a discard, and the scene's is copied just before that call
//     goes on (Unity leaves its depth flat by Present), or at Present when nothing ended it;
//   - a velocity candidate's write segment ends when it leaves the output merger.
//
// What the game's deferred contexts record is noted per command list and replayed where the immediate context runs it
// (d3d11list.1; Sekiro records its whole frame on deferred contexts and its immediate context only executes lists).
//   - A deferred context runs function bodies of its own, found on a deferred context of ours and hooked beside the
//     immediate context's (the same hooks: they tell the two apart by the context they are given). FinishCommandList
//     has a hook only there.
//   - Each deferred context of the device gets a Recorder when it is first seen: what its output merger holds, and the
//     notes of the list it is recording (ListNotes): binds, draws counted per binding with the first viewport they ran
//     through, depth clears and discards, and lists it executed itself. No lock: Direct3D lets one thread at a time use
//     a deferred context, and the notes are only read once FinishCommandList has handed them over. A Recorder is let go
//     when its context is destroyed (ContextWatch, the context's private data).
//   - FinishCommandList hands the notes to the list it made, as that list's private data: they live exactly as long as
//     the list, so a list executed again is replayed again and one never executed is dropped with it.
//   - The immediate context's ExecuteCommandList replays them, in order, through the paths its own calls take, just
//     before the list runs. Copies stay on the immediate context: a segment a list's clear or discard ends is copied
//     there, before the list runs, when the list drew nothing into that target before it; one the list itself both drew
//     and ended cannot be (skip in_list), and that frame's copy then falls to the end of the segment that is live at
//     Present, as usual. A list's end does not end a velocity target's segment (an engine splits a pass over lists
//     recorded side by side): it ends where draws go elsewhere, before the list that sends them there runs, or at
//     Present.
// SetJitter, SetGameEffects and OpenRedirect stay with the immediate context's own calls: nothing a deferred context
// records is changed. Calls from any other context (another device's) are passed on and only counted.
//
// The runtime keeps more than one body for a function and rewrites the context's table as it goes, so one hook for
// each slot is not enough. Measured on Windows 11 build 26300 (WARP):
//   - after a Flush 22 entries (the draws, clears, copies and updates) point at bodies that first check the device
//     and then call the ordinary body through a table of the runtime's own; the first such call puts the ordinary
//     bodies back into the context's table;
//   - multithread protection (ID3D10Multithread) replaces every entry by a locking body that does the work itself,
//     and those have an after-Flush set of their own.
// So every hook exists once for each body its slot may show. The first goes on when the hooks are placed, the others
// where the table shows them (PlaceShownBodies), and because one body may hand a call on to another, only the
// outermost hook a call passes observes it (Passing). Before this an observer attached right after a Flush had its
// draw hooks on the after-Flush bodies alone and saw next to no draw.
//
// SetJitter is the one thing here that changes what the game draws. While an offset is set, the viewports the game
// sets are remembered, and for as long as the scene's depth target is bound the ones that cover it are on the context
// moved by the offset. At any other binding the game's own are put back, and RSGetViewports answers with the game's
// own throughout. The draws that write depth are booked with the offset they really ran through, which is what
// CaptureFrame reports. With no offset set the two viewport hooks pass every call on after one atomic load. What a
// deferred context records is not moved.
//
// Lifetime: a target that may be copied is held by a reference of ours, as is the view it was last bound through, so
// an address that matches one of them is that object. No other pointer of the game's is kept past the call it came in.
#include "scene_feed/live_d3d11.h"
#include "scene_feed/census_policy.h"
#include "scene_feed/creation_policy.h"
#include "scene_feed/engine_motion.h"
#include "scene_feed/cost.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/scene_graph.h"
#include "scene_feed/layer_policy.h"
#include "scene_feed/mip_bias_policy.h"
#include "single_module.h"
#include <d3d11_1.h>
#include "scene_feed_dxbc/depth.h"
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>
#if !defined(MFG_SCENEFEED_TESTING)
#include "overlay_native.h"
#endif

namespace scene_feed::live11
{
namespace
{
using Microsoft::WRL::ComPtr;
using C = ID3D11DeviceContext;
using C1 = ID3D11DeviceContext1;

constexpr int kMaxTargets = 16;
constexpr int kMaxRetired = 8;
constexpr uint32_t kMaxViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
// A target neither bound nor drawn to for this many frames is let go: the game most likely released it, and ours
// would be its last reference. The scene's own targets stay until the pickers replace them.
constexpr uint64_t kForgetFrames = 90;
constexpr uint32_t kMaxPickLogs = 12;
// optiupscale.4: captures whose depth was not their frame's, logged one by one before every 2 s (CaptureFrame).
constexpr uint64_t kDepthMissLogs = 60;
// State::LogDrawDiagnosis: a line this often while no scene depth is picked, at most this many in a process.
constexpr ULONGLONG kDiagnosisMs = 5000;
constexpr uint32_t kMaxDiagnosisLines = 120;
// SetGameEffects: textures drawn into in one frame that are remembered, images made from the motion vectors in one
// frame, and the pixel-shader slots a full-screen draw is judged by.
constexpr uint32_t kEffectTextures = 128, kEffectMade = 32, kEffectReads = 16;
// SceneQuad: the pixel-shader slots a small draw is judged by, and the views whose answer is remembered for a frame.
constexpr uint32_t kQuadReads = 16, kSeenViews = 64;
// A compute pass's outputs looked at (GameEffectDispatch): its first unordered-access views.
constexpr uint32_t kComputeWrites = 8;
// The game's compute pass as its hook hands it in, for GameEffectDispatch to run where it takes the pass's place.
using RunPass = void (*)(void* call) noexcept;
// TakeConstants: frames, constant-buffer slots, floats per slot, and the largest buffer copied. 1024 floats: the
// whole of a 4 KB buffer (alpha.26). Unreal Engine 4 keeps its camera offset in its view's uniform buffer, past its
// matrices: the 64 floats read before never reached it (STAR WARS Jedi: Fallen Order, alpha.25).
constexpr uint32_t kDumpFrames = 16, kDumpSlots = 4, kDumpFloats = 1024, kDumpBufferBytes = 65536;
// LogConstants: the first frame's floats it lists, and how many that change per slot.
constexpr uint32_t kLogFirstFloats = 64, kLogChanging = 32;
// The game's camera offset (FindGameJitter): floats a frame keeps, copies in flight, frames of history, frames searched.
// A copy this many frames old is read waiting for it (a GPU running that far behind left gaps that kept the search
// from ever seeing 64 frames in a row: alpha.11 attempt 1, on WARP).
constexpr uint32_t kConstantFloats = kDumpSlots * kDumpFloats, kConstantsInFlight = 8, kConstantsHistory = 256, kJitterFrames = 160;
constexpr uint64_t kConstantsWaitAge = 5;
// WatchTone (taatone.1): squares of the frame looked at, their edge in pixels, and frames measured at once.
constexpr uint32_t kToneColumns = 8, kToneRows = 6, kToneEdge = 8, kToneSamples = 4;
static_assert(kToneColumns * kToneRows == live_policy::kToneTiles);
constexpr wchar_t kLogPrefix[] = L"SCENEFEED_LIVE d3d11 ";

// Why something was left out. One bit each: logged the first time, and shown by Describe for the frame it happened in.
constexpr uint32_t kSkipMsaa = 1u << 0;            // the scene's depth target is multisampled
constexpr uint32_t kSkipFeatureLevel = 1u << 1;    // below 11_0: no compute pass for the depth
// Bit 2 used to report a missing runtime compiler. Keep the remaining diagnostic bits stable.
constexpr uint32_t kSkipShader = 1u << 3;          // the device could not create the depth pass
constexpr uint32_t kSkipDeferred = 1u << 4;        // the device makes no deferred context (single-threaded device)
constexpr uint32_t kSkipList = 1u << 5;            // the depth pass's command list could not be finished
constexpr uint32_t kSkipDepthCopy = 1u << 6;       // our texture for the depth copy could not be created
constexpr uint32_t kSkipDepthShare = 1u << 7;      // no shared R32_FLOAT texture at this size
constexpr uint32_t kSkipVelocityMsaa = 1u << 8;    // a multisampled target in a velocity format
constexpr uint32_t kSkipVelocityShare = 1u << 9;   // no shared texture in the velocity target's format
constexpr uint32_t kSkipTableFull = 1u << 10;      // more scene-sized targets in one frame than are tracked
constexpr uint32_t kSkipInList = 1u << 11;         // a command list drew the segment to copy and ended it itself
constexpr const char* kSkipNames[] = {
    "msaa", "feature_level", "reserved", "shader", "no_deferred_context", "command_list", "depth_copy", "depth_share",
    "vel_msaa", "vel_share", "table_full", "in_list",
};

// Deferred contexts (d3d11list.1): contexts followed at once, events one list's notes keep, and how deep lists that
// execute lists are followed.
constexpr size_t kMaxRecorders = 128;
constexpr size_t kMaxListEvents = 65536;
constexpr uint32_t kMaxNesting = 4;
// The private data a deferred context and a command list carry for the observer.
// {8D1E4C27-5B9A-4F3E-A6C2-31D07E9B4F58}: a command list's notes (ListNotes).
constexpr GUID kNotesGuid = {0x8d1e4c27, 0x5b9a, 0x4f3e, {0xa6, 0xc2, 0x31, 0xd0, 0x7e, 0x9b, 0x4f, 0x58}};
// {2F6B9A13-C4E8-4D71-9B05-E7A3C18D6F92}: a deferred context's watch (ContextWatch).
constexpr GUID kWatchGuid = {0x2f6b9a13, 0xc4e8, 0x4d71, {0x9b, 0x05, 0xe7, 0xa3, 0xc1, 0x8d, 0x6f, 0x92}};

constexpr uint32_t kRefusedAntiCheat = 1u << 0;
constexpr uint32_t kRefusedContext = 1u << 1;
constexpr uint32_t kRefusedHooks = 1u << 2;
constexpr uint32_t kRefusedImplementation = 1u << 3;
constexpr uint32_t kRefusedSharing = 1u << 4;
constexpr uint32_t kRefusedMemory = 1u << 5;

// ---- read by every hook ----
std::atomic<bool> gAttached{false};
// The observed context, as the function bodies receive it. Compared, never dereferenced, by the hooks.
std::atomic<const void*> gImmediate{nullptr}, gImmediate1{nullptr};
// Draws on the immediate context since its output merger's targets last changed: the draw hooks' whole work.
std::atomic<uint32_t> gPendingDraws{0};
// Calls that reached the hooks from any other context. Not observed.
std::atomic<uint32_t> gOtherCalls{0};
// Every draw that reached the hooks, on the observed context and on others, never reset (State::LogDrawDiagnosis).
std::atomic<uint64_t> gDiagnosedDraws{0}, gDiagnosedOther{0};
// SetJitter's offset, both floats in one word (PackJitter); 0 is off. Read each time a viewport is moved.
std::atomic<uint64_t> gJitter{0};
// Whether the viewport hooks have work: an offset is set, or the context still holds viewports moved by one. While
// false they pass every call on, and the other hooks leave the viewports alone.
std::atomic<bool> gJitterLive{false};
// OpenRedirect's window is open: the target, viewport, scissor, clear and discard hooks have work. While false they
// pass every call on after this one load.
std::atomic<bool> gRedirectLive{false};
// The context holds a view of the game's own on the redirect's target (its back buffer): the game's final stretch of
// its smaller image, which would draw over the interface. Draws and clears are left out while it is set.
std::atomic<bool> gSkipDraws{false};
std::atomic<uint32_t> gSkippedDraws{0};
// Draws on the observed context while a window is open, for its trace (State::TraceBind).
std::atomic<uint32_t> gWindowDraws{0};
// Full-screen-shaped draws drawn through the game's own viewport while the scene's were moved (HoldJitter).
std::atomic<uint64_t> gHeldDraws{0};
// Draws of the same shape that were the scene's own and moved with it, and of the held ones those that compare depth
// and were held for the picture they read (State::SceneQuad).
std::atomic<uint64_t> gSceneQuads{0}, gReadingQuads{0};
// SetGameEffects. kEffectsWatch: full-screen draws are judged (State::GameEffectDraw) and what the frame draws into is
// noted; kEffectsBlur, kEffectsTaa: that effect of the game's is left out.
constexpr uint32_t kEffectsWatch = 1u << 0, kEffectsBlur = 1u << 1, kEffectsTaa = 1u << 2;
// What became of a game effect's pass, each logged once (State::effectLogged_).
constexpr uint32_t kEffectLoggedLeft = 1u << 0, kEffectLoggedRefused = 1u << 1, kEffectLoggedWaiting = 1u << 2,
    kEffectLoggedKept = 1u << 3, kEffectLoggedNoPlace = 1u << 4;
std::atomic<uint32_t> gEffects{0};
std::atomic<bool> gOutputBound{false};
// SetTaaHandler, SetTaaEvent (alpha.29): where Unreal's anti-aliasing pass goes for DLSS to take its place.
std::atomic<TaaHandler> gTaaHandler{nullptr};
std::atomic<bool> gTaaEvent{false};
std::atomic<bool> gRequireTrace{false};
std::atomic<bool> gSeparateTaaOutput{false}, gSeparateTaaScaled{false};
std::atomic<bool> gWatchScale{false};
std::atomic<engine_motion::Family> gMotionFamily{engine_motion::Family::eNone};   // SetMotionFamily
std::atomic<CameraOffset> gCameraOffset{nullptr};
std::atomic<uint64_t> gWholeScreen{0};   // SetWholeParts: the screen's width in the high half, its height in the low; 0 is off
thread_local int tInside = 0;
// globalfix.1 (NoteTaaMiss): why this thread's TAA handler did not take the pass, read right after it returns.
thread_local const char* tTaaMiss = nullptr;
// Lines that say why DLSS did not take the pass's place: the first, then each change of reason, up to this many.
constexpr uint32_t kTaaMissLogs = 8;
// Deferred contexts (d3d11list.1). gEpoch: the attachment notes are made in (each Attach starts a new one); gDevice:
// the attached device, compared only (a deferred context of another device is not followed); gDeferredHooked: the
// deferred contexts' FinishCommandList has its hook, so notes reach their lists.
std::atomic<uint64_t> gEpoch{0};
std::atomic<const void*> gDevice{nullptr};
std::atomic<bool> gDeferredHooked{false};
void PlaceShownBodies(ID3D11DeviceContext* context, ID3D11DeviceContext1* context1, bool deferred = false) noexcept;

// ---- the game's view buffer as it writes it (ue4view.1, live_policy::ReadUnrealView) ----
// Unreal Engine 4 writes each view's uniform buffer with Map(WRITE_DISCARD) on the immediate context just before the
// passes that read it. Once the anti-aliasing pass has been found, the sizes of the constant buffers it has bound are
// watched (gViewSizes): the Map hook notes a write to a constant buffer of one of those sizes, and the Unmap hook copies
// what the game wrote, before the mapping goes, into a store kept by buffer. At the pass, the buffers it has bound are
// looked up there: what the game wrote into each since the pass ran the frame before (`written` past the last look).
// A buffer the game creates with its contents, or fills another way, is never seen: then nothing is read, as before.
constexpr uint32_t kViewEntries = 24;          // buffers kept: the views of one frame (shadows, reflections) and more
constexpr uint32_t kViewFloats = 4096;         // 16 KB of a buffer at most
constexpr uint32_t kViewPending = 4;           // buffers mapped and not yet unmapped
constexpr uint32_t kViewSlots = 4;             // constant-buffer slots of the pass looked at (TakeConstants's)
struct ViewEntry
{
    const void* buffer = nullptr;   // compared, never dereferenced
    uint64_t written = 0;           // ViewStore::writes at the copy
    uint32_t floats = 0;
    float values[kViewFloats];
};
struct ViewStore
{
    SRWLOCK lock = SRWLOCK_INIT;
    ViewEntry entries[kViewEntries];
    struct Pending
    {
        const void* buffer = nullptr;
        const void* data = nullptr;
        uint32_t floats = 0;
    } pending[kViewPending];
    uint64_t writes = 0;            // copies made, never reset: an entry's `written` is the count at its copy
    uint64_t dropped = 0;           // mappings with no room among the pending ones
};
ViewStore gViews;
uint64_t ViewCopies() noexcept
{
    AcquireSRWLockShared(&gViews.lock);
    const uint64_t copies = gViews.writes;
    ReleaseSRWLockShared(&gViews.lock);
    return copies;
}
std::atomic<uint32_t> gViewSizes[kViewSlots]{};   // byte widths watched; 0 none
std::atomic<bool> gViewWatch{false};              // any watched: the Map hook has work
std::atomic<uint32_t> gViewMapped{0};             // pending mappings: the Unmap hook has work
std::atomic<bool> gViewRead{true};                // SetViewRead
// unityview.1 (State::ReadSceneCamera): the sizes of the vertex shader's constant buffers at the scene's depth draws,
// watched like the view buffer's (the camera's alone once it is found); SetCameraRead, and how many times it was
// switched on (a new search each time).
constexpr uint32_t kCameraSizes = 8;
// Frames of looking in a row without a camera before the log says so (kCameraReports times a run, the first
// kCameraDumps of them with the bound buffers' contents) and a camera found before is searched for afresh; the search
// goes on.
constexpr uint32_t kCameraSearchFrames = 600;
constexpr uint32_t kCameraReports = 4, kCameraDumps = 2;
constexpr uint32_t kCameraDumpBuffers = 6, kCameraDumpFloats = 128;
std::atomic<uint32_t> gCameraSizes[kCameraSizes]{};
// passcamera.1: where in its buffer the camera found last sits (floats from the buffer's start; UINT32_MAX none). A write
// that changes it there ends the run of draws that used it (CameraChanging).
std::atomic<uint32_t> gCameraPlace{UINT32_MAX};
std::atomic<bool> gCameraRead{false};
std::atomic<bool> gCameraTrusted{true};   // gamecam.1, SetCameraTrusted: the camera's offset may go to DLSS
std::atomic<uint32_t> gCameraEpoch{0};
// slowspells.1: once the buffers the camera is in are known (live_policy::CameraOwners), they alone are copied; and the
// frame number while a camera has not been found for long (live_policy::CameraTurn), 0 otherwise.
std::atomic<const void*> gCameraOwners[live_policy::CameraOwners::kMost]{};
std::atomic<bool> gCameraAlone{false};
std::atomic<uint64_t> gCameraTurns{0};
bool CameraOwner(const void* buffer) noexcept
{
    for (const std::atomic<const void*>& owner : gCameraOwners)
        if (owner.load(std::memory_order_relaxed) == buffer) return true;
    return false;
}
bool ViewSizesWatched() noexcept
{
    for (const std::atomic<uint32_t>& size : gViewSizes)
        if (size.load(std::memory_order_relaxed)) return true;
    return false;
}
bool CameraSizesWatched() noexcept
{
    for (const std::atomic<uint32_t>& size : gCameraSizes)
        if (size.load(std::memory_order_relaxed)) return true;
    return false;
}
void ForgetCameraSizes() noexcept
{
    for (std::atomic<uint32_t>& size : gCameraSizes) size.store(0, std::memory_order_relaxed);
    gCameraAlone.store(false, std::memory_order_release);
    gCameraTurns.store(0, std::memory_order_relaxed);
}
void DescribeShownBody(ID3D11DeviceContext* context, int index, char* text, size_t count) noexcept;

// Guards the state behind gState. Never taken by a draw hook.
SRWLOCK gLock = SRWLOCK_INIT;

// ---- only under gAttachMutex ----
std::mutex gAttachMutex;
bool gHooksPlaced = false;
void* gHookedBody = nullptr;        // one of the bodies the hooks went on first: its module is the implementation
uint32_t gRefusalsLogged = 0;

void LogLine(const wchar_t* format, ...) noexcept
{
    wchar_t text[768];
    constexpr size_t prefix = std::size(kLogPrefix) - 1;
    std::memcpy(text, kLogPrefix, sizeof(kLogPrefix));
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text + prefix, std::size(text) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(text);
}

void Refuse(uint32_t bit, const wchar_t* why) noexcept
{
    if (gRefusalsLogged & bit) return;
    gRefusalsLogged |= bit;
    LogLine(L"not attached: %ls", why);
}

const char* SkipName(uint32_t reason) noexcept
{
    for (size_t bit = 0; bit < std::size(kSkipNames); ++bit)
        if (reason == (1u << bit)) return kSkipNames[bit];
    return "unknown";
}

void FormatText(DXGI_FORMAT format, char* text, size_t count) noexcept
{
    const char* name = nullptr;
    switch (format) {
    case DXGI_FORMAT_UNKNOWN: name = "-"; break;
    case DXGI_FORMAT_D32_FLOAT: name = "D32_FLOAT"; break;
    case DXGI_FORMAT_R32_TYPELESS: name = "R32"; break;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: name = "D32S8"; break;
    case DXGI_FORMAT_R32G8X24_TYPELESS: name = "R32G8X24"; break;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: name = "D24S8"; break;
    case DXGI_FORMAT_R24G8_TYPELESS: name = "R24G8"; break;
    case DXGI_FORMAT_D16_UNORM: name = "D16"; break;
    case DXGI_FORMAT_R16_TYPELESS: name = "R16"; break;
    case DXGI_FORMAT_R16G16_FLOAT: name = "R16G16_FLOAT"; break;
    case DXGI_FORMAT_R16G16_UNORM: name = "R16G16_UNORM"; break;
    case DXGI_FORMAT_R16G16_SNORM: name = "R16G16_SNORM"; break;
    case DXGI_FORMAT_R32G32_FLOAT: name = "R32G32_FLOAT"; break;
    case DXGI_FORMAT_R16G16B16A16_UNORM: name = "R16G16B16A16_UNORM"; break;
    case DXGI_FORMAT_R16G16B16A16_SNORM: name = "R16G16B16A16_SNORM"; break;
    case DXGI_FORMAT_R8G8_UNORM: name = "R8G8_UNORM"; break;
    case DXGI_FORMAT_R8G8_SNORM: name = "R8G8_SNORM"; break;
    default: break;
    }
    if (name) snprintf(text, count, "%s", name);
    else snprintf(text, count, "format%u", unsigned(format));
}

// SetJitter's offset as one word: x in the high half, y in the low. (0, 0) is 0, and nothing else is.
uint64_t PackJitter(float x, float y) noexcept
{
    uint32_t high = 0, low = 0;
    std::memcpy(&high, &x, sizeof(high));
    std::memcpy(&low, &y, sizeof(low));
    // Minus zero is zero: equal offsets have to be equal words.
    if (!(high << 1)) high = 0;
    if (!(low << 1)) low = 0;
    return (uint64_t(high) << 32) | low;
}

void UnpackJitter(uint64_t packed, float& x, float& y) noexcept
{
    const uint32_t high = uint32_t(packed >> 32), low = uint32_t(packed);
    std::memcpy(&x, &high, sizeof(x));
    std::memcpy(&y, &low, sizeof(y));
}

// How the draws that wrote a depth target were rasterised, for the capture's jitter fields.
struct JitterUse
{
    uint32_t moved = 0, plain = 0;     // draws through a moved viewport, and through the game's own
    uint64_t offset = 0;               // the moved draws' offset (PackJitter); the latest when they differ
    bool offsets = false;              // they differ
    void Add(uint32_t draws, uint64_t packed) noexcept
    {
        if (!packed)
        {
            plain += draws;
            return;
        }
        offsets = offsets || (moved && offset != packed);
        moved += draws;
        offset = packed;
    }
    bool Mixed() const noexcept { return offsets || (moved && plain); }
};

// One scene-sized target of the game's: a depth target, or a render target in a velocity format.
struct Target
{
    ComPtr<ID3D11Texture2D> texture;   // our reference: the game may release its own at any time
    ComPtr<ID3D11View> view;           // the view it was last bound through, held so that its address identifies it
    bool viewWrites = true;            // depth: that view allows depth writes
    uint64_t key = 0;                  // the identity the feed sees (addresses get reused)
    uint64_t seenFrame = 0;
    uint32_t mip = 0, slice = 0, subresource = 0;
    uint32_t width = 0, height = 0, samples = 1, quality = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;   // depth: the texture's format; velocity: the view's
    uint32_t rank = 0;                 // velocity: live_policy::VelocityRank
    uint32_t frameDraws = 0;           // draws while it was bound, this frame
    uint32_t heldDraws = 0;            // depth: full-screen passes HoldViewports kept out of those, this frame
    uint32_t segmentDraws = 0;         // of them, since its content was last copied, cleared or discarded
    uint32_t segments = 0;             // write segments that ended this frame
    JitterUse jitter;                  // depth: how the draws of segmentDraws were rasterised
    live_policy::DepthDirection direction;   // depth: from the clear that began the current segment
    // What the picker compares: the same number with an offset set and without one. Without the held draws a target
    // lost them as soon as it was picked, another one won, lost its own, and the two took turns (Krypta FM: the scene's
    // 1852 draws and its depth pass's 1711, every kDepthSwitchFrames).
    uint32_t PickDraws() const noexcept { return frameDraws + heldDraws; }
};

// Everything judged against the output size; dropped as a whole when that size changes.
struct Tracking
{
    Target depth[kMaxTargets];
    Target velocity[kMaxTargets];
    live_policy::DepthPicker depthPicker, velocityPicker;
    // indiefix.2: scene targets drawn in turns. mainDepth follows them from frame to frame while the picker holds on to
    // the one it chose, whose key the capture goes on naming.
    live_policy::DepthTurns depthTurns;
    uint64_t depthTurn = 0;      // the next frame's target (0: no turns)
    bool turning = false, turnsLogged = false;
    live_policy::SegmentCapture depthSegment{live_policy::kMinSceneDraws}, velocitySegment{1};
    int mainDepth = -1, mainVelocity = -1;

    // What the output merger holds, as the hooks saw it.
    int boundDepth = -1;
    bool boundDepthWrites = false;
    bool boundDepthUntracked = false;   // a depth-stencil view is bound that TargetOf turned down (DrawDiagnosis)
    int boundVelocity[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    uint32_t boundVelocityCount = 0;
    // The views of the last call that set them, compared by address only: the context holds what is bound.
    const void* lastRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    const void* lastDsv = nullptr;
    bool lastValid = false;

    bool frameOpen = true;       // between EndFrame and CaptureFrame: the game's frame
    bool statsClosed = false;    // this frame's statistics went to the pickers
    uint32_t depthTargets = 0, velocityCandidates = 0;
    uint32_t lists = 0;          // command lists the game executed on the immediate context this frame
    uint32_t listsReplayed = 0;  // of them, lists whose notes were replayed (the rest were not seen recording)
    uint32_t heldVelocity = 0;   // velocity targets, by index, a list left bound when it ended: their segments stay open
    uint32_t movedViewports = 0; // viewports put on the context in moved form this frame (SetJitter)
    uint32_t reasons = 0;        // kSkip bits of this frame
    const char* depthWhy = "none";      // where this frame's depth copy was taken
    const char* velocityWhy = "none";
};

// Our texture of the depth target's typeless family, filled inside the hooks, read by the depth pass at Present.
struct DepthCopy
{
    uint32_t samples = 1, quality = 0;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> view;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t key = 0;            // the target it holds
    uint64_t frame = 0;          // the frame it was taken in
    uint32_t draws = 0;          // the draws of the segment it holds
    JitterUse jitter;            // how those draws were rasterised
    live_policy::DepthDirection direction;
};

struct Shared
{
    ComPtr<ID3D11Texture2D> texture;
    HANDLE handle = nullptr;
    uint64_t generation = 0;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    // The shape that could not be created, so it is not tried again every frame.
    uint32_t failedWidth = 0, failedHeight = 0;
    DXGI_FORMAT failedFormat = DXGI_FORMAT_UNKNOWN;
};

// A handle whose texture was created again. It closes once a CaptureFrame reported its successor.
struct DepthChannel
{
    DepthCopy copy;
    Shared shared;
    ComPtr<ID3D11UnorderedAccessView> target;
    ComPtr<ID3D11Texture2D> scratch;
};

struct Retired
{
    HANDLE handle = nullptr;
    bool published = false;
};

// What the shared textures hold, reported until the next copy replaces it.
struct Kept
{
    uint64_t depthKey = 0;
    uint32_t depthDraws = 0;
    JitterUse depthJitter;
    live_policy::DepthDirection direction;
    uint64_t velocityKey = 0;
    uint32_t velocityDraws = 0;
    DXGI_FORMAT velocityFormat = DXGI_FORMAT_UNKNOWN;
};

// Unreal's anti-aliasing pass for the TAA handler (alpha.29): filled under the lock by GameEffectDispatch, handed to
// the handler by ReplaceDispatch once the lock is let go. The references keep the game's textures alive for the call.
struct TaaPending
{
    bool ready = false;
    ComPtr<ID3D11Texture2D> picture, output;
    TaaPass pass;
    // The game's pass, not run because DLSS takes its place (alpha.32): run after all when the handler did not.
    RunPass run = nullptr;
    void* call = nullptr;
};

// The last finished frame, for Describe.
struct Shown
{
    bool valid = false;
    uint32_t depthTargets = 0, velocityCandidates = 0;
    uint64_t depthKey = 0, velocityKey = 0;
    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN, velocityFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t depthWidth = 0, depthHeight = 0, depthSegmentDraws = 0, depthSegments = 0, velocityDraws = 0;
    const char* depthWhy = "none";
    const char* velocityWhy = "none";
    bool reversedKnown = false, reversed = false;
    uint32_t lists = 0, listsReplayed = 0, other = 0, reasons = 0;
    uint32_t movedViewports = 0;
    JitterUse depthJitter;       // of the depth the shared texture holds, as CaptureFrame reported it
};

// ---- deferred contexts (d3d11list.1): what a command list did, noted while a deferred context recorded it ----
// One event of a list's notes. The objects an event names (views, a resource, another list's notes) are the notes'
// (ListNotes::objects), so they live as long as the notes, whatever the game releases meanwhile.
// An identity hint only. A recorder compares it against its own live view
// before creating a list-private copy. Publication rechecks key and epoch.
std::atomic<const void*> gListDepth{nullptr}, gListVelocity{nullptr};
std::atomic<uint64_t> gListBytes{0};
constexpr uint64_t kListBytes = 256ull * 1024 * 1024;

struct ListCapture
{
    Target depth, velocity;
    uint64_t frame = 0, epoch = 0;
    void Save(const Target& target, bool isDepth, ID3D11Texture2D* saved, uint32_t draws, JitterUse jitter) noexcept
    {
        if (target.subresource || !saved) return;
        Target& copy = isDepth ? depth : velocity;
        copy = target;
        copy.texture = saved;
        copy.view.Reset();
        copy.segmentDraws = draws;
        copy.jitter = jitter;
    }
};

enum class NoteKind : uint8_t
{
    eBind,         // the output merger's targets: `count` colour views, then the depth view, from objects[first]
    eDraws,        // `count` draws into what the last eBind named, through `area` (the context's first viewport)
    eClearDepth,   // a clear of the depth plane of the view at objects[first], to `value`
    eDiscard,      // a discard of the resource at objects[first]
    eLeaving,    // a selected vector target unbound after draws on this list
    eExecute,      // the list whose notes are at objects[first] ran here (null: a list that was not seen recording)
};

struct NoteEvent
{
    NoteKind kind = NoteKind::eDraws;
    uint32_t count = 0;
    uint32_t first = 0;
    float value = 0.0f;
    float area[4]{};             // eDraws: TopLeftX, TopLeftY, Width, Height (Width 0: none known, or no depth target bound)
};

// A command list's notes, carried as its private data (kNotesGuid): they go when the list goes. Made by the one thread
// recording on the deferred context and only read once FinishCommandList has handed them over, so they need no lock.
class ListNotes final : public IUnknown
{
public:
    std::vector<NoteEvent> events;
    std::vector<ComPtr<IUnknown>> objects;
    uint64_t epoch = 0;          // the attachment they were made in (gEpoch)
    bool overflowed = false;     // more happened than is kept, or memory ran out: the list counts as one not seen
    uint64_t bytes = 0;
    uint32_t saves = 0;
    ~ListNotes() { if (bytes) gListBytes.fetch_sub(bytes, std::memory_order_relaxed); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!left) delete this;
        return left;
    }

private:
    std::atomic<ULONG> refs_{1};
};

// The notes a list carries (null: none, or not this attachment's). The reference is the caller's.
ComPtr<ListNotes> NotesOf(ID3D11CommandList* list) noexcept
{
    ComPtr<ListNotes> notes;
    IUnknown* held = nullptr;
    UINT size = sizeof(held);
    if (!list || FAILED(list->GetPrivateData(kNotesGuid, &size, &held)) || size != sizeof(held) || !held) return notes;
    notes.Attach(static_cast<ListNotes*>(held));   // our GUID: our object, and GetPrivateData gave a reference
    if (notes->epoch != gEpoch.load(std::memory_order_acquire)) notes.Reset();
    return notes;
}

bool CreateShared(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, UINT bindFlags,
    ComPtr<ID3D11Texture2D>& texture, HANDLE& handle) noexcept
{
    texture.Reset();
    handle = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bindFlags;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<IDXGIResource1> resource;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || !texture || FAILED(texture.As(&resource))
        || FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))
        || !handle)
    {
        texture.Reset();
        handle = nullptr;
        return false;
    }
    return true;
}

// URP may draw the upsample into a native camera target, add native UI, then
// blit that target to the swap chain. Learn this one extra hop from actual
// presents. Never retain a game object, or trust a recycled COM address.
struct UrpBlit
{
    struct Draw {
        uint64_t target = 0, shader = 0;
        UINT slot = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool operator==(const Draw&) const = default;
    };
    Draw candidate{}, learned{};
    uint64_t screen = 0, linked = 0;
    unsigned repeats = 0;
    bool ambiguous = false, attempted = false, presented = false;

    void Begin(Draw draw) noexcept
    {
        if (candidate.target || !draw.target || !draw.shader) ambiguous = true;
        candidate = draw;
    }
    bool Trusted() const noexcept
    {
        return !ambiguous && screen && repeats >= 2 && candidate.target && candidate == learned;
    }
    void Write(uint64_t dst, uint64_t source = 0) noexcept
    {
        if (!candidate.target || !dst) return;
        if (dst == candidate.target) ambiguous = true;
        if (dst == screen) linked = source == candidate.target ? dst : 0;
    }
    bool Finish(uint64_t back) noexcept
    {
        const bool visible = !ambiguous && back && linked == back && candidate.target && back != candidate.target;
        repeats = !visible ? 0 : candidate == learned ? (std::min)(2u, repeats + 1) : 1;
        learned = visible ? candidate : Draw{};
        screen = back;
        presented = true;
        return !attempted || visible;
    }
    void Next() noexcept
    {
        if (!presented) { *this = {}; return; }
        candidate = {};
        linked = 0;
        ambiguous = attempted = presented = false;
    }
};

// Guarded by gLock; the members' names end in an underscore so no local hides one.
struct State
{
    bool attached_ = false;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> immediate_;
    ComPtr<ID3D11DeviceContext1> immediate1_;   // the same context, where it has the interface: the discards' table
    ComPtr<ID3D11DeviceContext> recorder_;      // a deferred context of ours: Present's command list is recorded on it
    ComPtr<ID3D11ComputeShader> convert_, convertMs_;
    // MFG Unlock 1.13.1: vectors of two 32-bit floats (Rise of the Tomb Raider) on their way to the shared texture of two
    // 16-bit ones: a copy a shader can read, and what it writes.
    ComPtr<ID3D11ComputeShader> narrow_;
    ComPtr<ID3D11Texture2D> wide_;
    ComPtr<ID3D11ShaderResourceView> wideRead_;
    ComPtr<ID3D11UnorderedAccessView> narrowWrite_;
    bool narrowFailed_ = false;
    ComPtr<ID3D11Buffer> depthParams_;
    uint32_t depthValues_[4]{};
    uint32_t depthBlock_ = 0;                   // the kSkip bit that keeps depth from being converted here (0: none)
    uint32_t outputWidth_ = 0, outputHeight_ = 0;

    Tracking tracking_;
    graph::Discovery graph_;
    uint64_t tracedFrame_ = 0;
    uintptr_t presented_ = 0;                      // the image presented last (Displayed): compared, never used
    const char* directKept_ = nullptr;          // why a direct anti-aliasing pass was left to the game, logged once each
    bool RecordPass(bool compute, const live_policy::EffectRead* reads, uint32_t rc,
        const live_policy::EffectWrite* writes, uint32_t wc) noexcept;
    void Displayed(ID3D11Texture2D* target) noexcept;
    // gameprofile.3: the last passes of a frame, up to the presented image, in the log (TracePath). An engine whose
    // anti-aliasing DLSS cannot take the place of shows here what it does between that pass and the screen: what each
    // one reads and writes, at which size, and through which viewport.
    struct PathPicture { graph::Id id = 0; uint32_t width = 0, height = 0, format = 0; };
    struct PathView { size_t step = 0; float left = 0, top = 0, width = 0, height = 0; };
    PathPicture pathPictures_[64]{};
    PathView pathViews_[96]{};
    uint32_t pathPictureCount_ = 0, pathViewCount_ = 0, pathLogs_ = 0;
    uint64_t pathNext_ = 0, pathShape_ = 0;
    bool pathOn_ = false;
    void NotePath(bool compute, size_t before, const live_policy::EffectRead* reads, uint32_t rc,
        const live_policy::EffectWrite* writes, uint32_t wc) noexcept;
    void TracePath(ID3D11Texture2D* target) noexcept;
    // RecordPass, for the log: small draws over a picture this frame, and the last that replaced one, with what they read.
    struct Replaced
    {
        uintptr_t target = 0;
        uint32_t reads = 0, width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    Replaced replaced_[16];
    uint32_t replacedNext_ = 0, drawnOver_ = 0, shortTraces_ = 0;
    DepthChannel primary_, secondary_;
    Shared sharedVelocity_, otherVelocity_;
    Shared beforeUi_;
    layers::Sequence overlay_;
    uintptr_t displayed_[8]{}, boundOutput_ = 0;
    uint32_t nextDisplay_ = 0;
    // Why the picture before the interface was or was not kept: this frame's last reason so far, and the frame before's.
    const char* splitWhy_ = "-";
    const char* splitShown_ = "-";
    bool KnownOutput(const void* pointer) const noexcept
    {
        if (pointer) for (auto id : displayed_) if (id == reinterpret_cast<uintptr_t>(pointer)) return true;
        return false;
    }
    void OutputBind(ID3D11RenderTargetView* first, bool single) noexcept
    {
        boundOutput_ = 0;
        if (first && displayed_[0] && gEffects.load(std::memory_order_relaxed)) {
            ComPtr<ID3D11Resource> resource;
            first->GetResource(&resource);
            if (KnownOutput(resource.Get())) {
                if (single) boundOutput_ = reinterpret_cast<uintptr_t>(resource.Get());
                else {
                    overlay_.Clear();
                    splitWhy_ = "bound_as_the_scene";
                }
            }
        }
        gOutputBound.store(boundOutput_ != 0,std::memory_order_relaxed);
    }
    bool BesideScene(int depth) const noexcept;
    void OutputDraw(uint32_t count, uint32_t instances) noexcept;
    void OutputPresented(ID3D11Texture2D* target, Capture* present) noexcept;
    uint64_t probeDepth_ = 0, probeVelocity_ = 0;
    uint64_t otherVelocityFrame_ = 0, otherDepthFrame_ = 0, copiedVelocity_ = 0;
    // The depth pass writes through this: a view of the shared texture, or of primary_.scratch where the shared texture
    // took no unordered access view (the pass's result is then copied across).
    Retired retired_[kMaxRetired];
    Kept kept_;
    Shown shown_;
    uint64_t depthFreshFrame_ = 0, velocityFreshFrame_ = 0;
    // optiupscale.4: captures that handed over this frame's depth and those that did not (a miss resets DLSS's warm-up),
    // and when a miss was last logged.
    uint64_t depthFreshCaptures_ = 0, depthMissedCaptures_ = 0;
    ULONGLONG depthMissMs_ = 0;

    // SetJitter: the rasteriser's viewports as the game set them, and which of them the context holds in moved form.
    // They describe the context, not the output size, so they are no part of tracking_.
    D3D11_VIEWPORT viewports_[kMaxViewports]{};
    uint32_t viewportCount_ = 0;
    bool viewportsKnown_ = false;               // false: set where the hooks did not look; read back when needed
    uint32_t movedMask_ = 0;                    // one bit per viewport the context holds moved (0: the game's own)
    uint64_t movedBy_ = 0;                      // the offset they were moved by (PackJitter)
    uint64_t heldBy_ = 0;                       // HoldViewports: the offset to put back after a full-screen draw
    // ScenePicture's answers: the view by address only, good for `frame` and the scene's target `scene` (its key).
    struct SeenView
    {
        const void* view = nullptr;
        uint64_t frame = 0, scene = 0;
        bool picture = false;
    };
    SeenView seenViews_[kSeenViews]{};
    bool swapping_ = false;                     // inside a SwapDeviceContextState: no call of ours on the context

    // Deferred contexts (d3d11list.1): a list's notes are being replayed (ListExecuting), and the targets, by index, the
    // list drew into so far: what they hold is not on the GPU before the list runs, so none of them is copied then.
    bool replaying_ = false;
    uint32_t listDrawnDepth_ = 0, listDrawnVelocity_ = 0;
    ListCapture* recording_ = nullptr;
    ID3D11Texture2D* saved_ = nullptr;  // borrowed only during replay of one destructive operation
    bool listBoundary_ = false;                 // the targets are read again after a list ran (Bind holds velocity segments)

    // LastColourTarget: slot 0 of the bind the context holds (the context's reference keeps it alive while it is
    // bound, so the address is the view), and the last view draws went to (ours: a reference, let go every frame).
    ID3D11RenderTargetView* boundColour_ = nullptr;
    ScaleHandler scaleHandler_ = nullptr;
    uint32_t scaleWidth_ = 0, scaleHeight_ = 0;
    bool scaleUrp_ = false;
    UrpBlit blit_;
    struct {
        unsigned frames = 0, depth = 0, native = 0, plain = 0, missing = 0, ambiguous = 0;
        unsigned declared = 0, direct = 0, offscreen = 0, forwarded = 0, calls = 0;
    } scaleStats_;
    ComPtr<ID3D11RenderTargetView> drawnColour_;

    // OpenRedirect's window. Every reference here is let go when it closes.
    struct Redirect
    {
        bool open = false;
        // camera: where the camera finished the scene; upscaled: DLSS's image of it at the target's size; target: the
        // back buffer. source: the game's own smaller screen texture (live_policy::ScreenTexture knows it from the
        // windows before), from its first bind after the scene event (none while the camera's image already has the
        // target's size).
        ComPtr<ID3D11Texture2D> camera, upscaled, target, source;
        uint32_t sourceWidth = 0, sourceHeight = 0, targetWidth = 0, targetHeight = 0;
        float scaleX = 1.0f, scaleY = 1.0f;
        DXGI_FORMAT family = DXGI_FORMAT_UNKNOWN;   // the target's typeless family, which the interface texture has
        // Ours on the interface texture, one per view format the game bound the source through, and ours on DLSS's
        // image, one per view format the game bound the camera's image through (what it draws into the camera's image
        // after the scene, its interface in Subnautica, goes onto DLSS's image at the target's size).
        ComPtr<ID3D11RenderTargetView> views[4];
        ComPtr<ID3D11RenderTargetView> cameraViews[4];
        uint32_t cameraBinds = 0;
        // Ours on `upscaled`, one per view format the game read `camera` through, and the game's own views of
        // `camera` in the pixel-shader slots ours took (put back when the window closes).
        // `screenReads`: ours on the interface texture, for the game's reads of `source` (its stretch, screenrole.1).
        ComPtr<ID3D11ShaderResourceView> reads[4];
        ComPtr<ID3D11ShaderResourceView> screenReads[4];
        ComPtr<ID3D11ShaderResourceView> gameReads[32];
        uint32_t swappedReads = 0;                  // one bit per slot that holds ours now
        // The textures of `source`'s size and family the game bound in this window (compared only, never dereferenced),
        // with the binds of such textures before each one's first; for each pixel-shader slot, 1 + which of them it
        // reads; and the one the first draw into the back buffer read (1 + index).
        struct Sized
        {
            ID3D11Resource* texture = nullptr;
            uint64_t serial = 0;
            uint32_t bind = 0;
        };
        Sized sized[8];
        uint32_t sizedCount = 0, sizedBinds = 0;
        uint8_t readSlots[32]{};
        uint32_t stretched = 0;
        bool onTarget = false;                      // the game's draws go to the back buffer
        uint32_t drawsFrom = 0;                     // gWindowDraws when that was last looked at (SettleStretch)
        bool lost = false;                          // a read of `source` could not be given ours
        // A depth-stencil view of the game's at `source`'s size, its texture, and ours at `target`'s, for this window.
        // Another view of the same texture finds the same stand-in, and a clear through any view of it reaches ours.
        ComPtr<ID3D11DepthStencilView> gameDepths[2], ourDepths[2];
        ComPtr<ID3D11Resource> gameDepthTextures[2];
        // The game's last clear in the window of a depth texture that has no stand-in yet: the stand-in starts with it.
        ComPtr<ID3D11Resource> clearedTexture;
        UINT clearedFlags = 0;
        float clearedDepth = 1.0f;
        UINT8 clearedStencil = 0;
        // The game's last bind, as it asked for it: put back when the window closes while ours are on the context.
        ComPtr<ID3D11RenderTargetView> gameViews[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        UINT gameCount = 0;
        ComPtr<ID3D11DepthStencilView> gameDepth;
        bool substituted = false;               // the context holds ours: viewports and scissors on it are scaled
        bool viewportsScaled = false, scissorsScaled = false;
        D3D11_RECT scissors[kMaxViewports]{};   // the game's own
        uint32_t scissorCount = 0;
        bool scissorsKnown = false;
        uint32_t binds = 0, depths = 0, clears = 0, discards = 0, substitutions = 0;   // this window's, for Describe
    };
    Redirect redirect_;
    // Which texture is the game's screen, from the windows before; the place said in the log last (1 + bind).
    live_policy::ScreenTexture screen_;
    uint32_t screenSaid_ = 0, screenLines_ = 0;
    // The interface texture: the target's size, its typeless family. The game's screen texture is drawn into it at
    // that size, and the game's reads of that texture read it (its stretch over the target is texel for texel then).
    // Kept across frames.
    ComPtr<ID3D11Texture2D> ui_;
    uint32_t uiWidth_ = 0, uiHeight_ = 0;
    DXGI_FORMAT uiFormat_ = DXGI_FORMAT_UNKNOWN;
    // Our depth-stencil textures at the target's size, kept across frames (they hold nothing of the swap chain's).
    struct RedirectDepth
    {
        ComPtr<ID3D11Texture2D> texture;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t width = 0, height = 0;
    };
    RedirectDepth redirectDepth_[2];
    // A window's passes, logged every so often (TraceBind): what the game binds after the scene event, with its size,
    // format, draws, and the reads of the camera's image that went to DLSS's.
    struct TraceEntry
    {
        char tag = '-';              // C camera image, S screen texture, B back buffer, c/s ours rebound, o other, - none
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t draws = 0, reads = 0;
        bool redirected = false;
    };
    TraceEntry trace_[24];
    uint32_t traceCount_ = 0, traceDropped_ = 0, traceDrawsBefore_ = 0, traceReadsBefore_ = 0;
    bool traceOn_ = false;
    ULONGLONG traceMs_ = 0;
    // The last window, for Describe: 0 frames when none opened since the last Snapshot.
    struct RedirectShown
    {
        uint32_t windows = 0, binds = 0, depths = 0, draws = 0, clears = 0, discards = 0, substitutions = 0, cameraBinds = 0;
        uint32_t failed = 0;          // a bind of the source could not be redirected: the window closed early
        uint32_t stretched = 0;       // the game's stretch over the target read the interface texture
        const char* why = "";         // why it closed early
        uint32_t sourceWidth = 0, sourceHeight = 0, targetWidth = 0, targetHeight = 0;
    };
    RedirectShown redirectFrame_, redirectShown_;

    // Never retain game resources across a resize. An address alone can be
    // reused by a different texture before the next frame reads its history.
    struct EffectTexture
    {
        ID3D11Resource* address = nullptr; // compared only, never dereferenced
        uint64_t serial = 0;
    };
    struct EffectsFrame
    {
        EffectTexture drawn[kEffectTextures]{};
        EffectTexture before[kEffectTextures]{};
        EffectTexture made[kEffectMade]{};
        uint32_t drawnCount = 0, beforeCount = 0, madeCount = 0;
    };
    EffectsFrame effects_;
    // Per live_policy::GameEffect since the attach: found, left out, and asked to be left out where no copy could.
    uint64_t effectSeen_[3]{}, effectLeft_[3]{}, effectRefused_[3]{};
    // Full-screen draws GameEffectDraw judged, and of them those that read the scene's vectors or an image made from
    // them; and the trace lines written (TraceEffect: an engine whose blur or anti-aliasing is never found, alpha.23).
    uint64_t fullscreenJudged_ = 0, fullscreenVectors_ = 0;
    uint32_t effectTraces_ = 0;
    // The same for compute passes (GameEffectDispatch, alpha.25), and their trace lines.
    uint64_t computeJudged_ = 0, computeVectors_ = 0;
    uint64_t computeTaaFrame_ = 0;   // the frame whose compute anti-aliasing pass was judged (one a frame, alpha.26)
    uint32_t computeTraceWidth_ = 0, computeTraceHeight_ = 0;   // the scene the traces were taken at (alpha.31)
    // The viewports the scene's depth draws ran through this frame, with their draws (alpha.29, FrameRegion), and the
    // parts the last copies were cut to.
    struct RegionCount
    {
        D3D11_VIEWPORT viewport{};
        uint64_t draws = 0;
    };
    RegionCount regions_[4]{};
    uint64_t regionsFrame_ = 0;
    live_policy::SceneRegion depthRegion_, velocityRegion_;
    bool regionLogged_ = false;
    // Unreal's anti-aliasing pass handed to the TAA handler (alpha.29): ones DLSS took the place of, ones it did not.
    uint64_t taaEvents_ = 0, taaEventMisses_ = 0;
    bool taaEventLogged_ = false;
    uint32_t taaMissLines_ = 0;
    const char* taaMissLogged_ = nullptr;
    void NoteRegion(uint32_t draws, const D3D11_VIEWPORT* viewport) noexcept;
    live_policy::SceneRegion FrameRegion(uint32_t width, uint32_t height) const noexcept;
    void TaaEventDone(bool done, ID3D11Texture2D* pixelOutput = nullptr) noexcept;
    uint32_t computeTraces_ = 0;
    void TraceEffect(const live_policy::EffectRead* reads, uint32_t readCount, const live_policy::EffectWrite* writes,
        uint32_t writeCount, const live_policy::EffectVerdict& verdict, bool plain, uint32_t sceneWidth, uint32_t sceneHeight,
        bool compute) noexcept;
    uint32_t CollectReads(ID3D11ShaderResourceView* const* views, uint32_t viewCount, const Target* vectors,
        live_policy::EffectRead* reads, ComPtr<ID3D11Resource>* readTextures, bool* readWhole) noexcept;
    bool ApplyEffect(live_policy::EffectVerdict verdict, uint32_t asked, const live_policy::EffectRead* reads,
        uint32_t readCount, const ComPtr<ID3D11Resource>* readTextures, const bool* readWhole,
        const live_policy::EffectWrite* writes, uint32_t writeCount, const ComPtr<ID3D11Resource>* writeTextures,
        const bool* writeWhole, RunPass run, void* call, uint32_t groupsX, uint32_t groupsY, TaaPending* pending,
        shader_threads::Group threads = {}, int direct = -1) noexcept;
    // Per GameEffect, the outcomes already logged (kEffectLogged*): each one once, with what the pass reads.
    uint32_t effectLogged_[3]{};
    // TakeConstants: the game's temporal anti-aliasing pass's constants, every frame it runs. Copies in flight (frame 0:
    // free), the history they are read into (a frame's slot is its number modulo kConstantsHistory; NaN: not read), and
    // the camera offset found in them (live_policy::FindGameJitter).
    struct TaaConstants
    {
        struct Pending
        {
            ComPtr<ID3D11Buffer> staging[kDumpSlots];
            uint32_t bytes[kDumpSlots]{}, offset[kDumpSlots]{}, size[kDumpSlots]{};
            uint64_t frame = 0;
        };
        struct Entry
        {
            uint64_t frame = 0;
            float values[kConstantFloats]{};
        };
        Pending pending[kConstantsInFlight];
        Entry history[kConstantsHistory];
        uint32_t bytes[kDumpSlots]{}, offset[kDumpSlots]{};   // the last copy's, for the log
        uint64_t lastTaken = 0;
        // Frames read into the history, copies left untaken for want of a free one (each a gap), and reads that waited.
        uint64_t read = 0, gaps = 0, waited = 0;
        bool logged = false, searchLogged = false;
        ULONGLONG searchLoggedAt = 0;   // a search that finds nothing is logged again a minute on
        live_policy::GameJitterFind jitter;
        // floor.2: the place the offset was last found at, looked at first once it is lost (RefindGameJitter); and the
        // frame it was lost on, for the log.
        live_policy::GameJitterFind remembered;
        uint64_t lostAt = 0;
        uint32_t misses = 0, losses = 0, refinds = 0;
    };
    TaaConstants constants_;
    float jitterRows_[kJitterFrames * kConstantFloats]{};   // FindGameJitter's rows, oldest first
    // This frame's anti-aliasing pass, left out, and the camera offset it was drawn with (PredictGameJitter); and the
    // last one the status line reports.
    uint64_t taaLeftOutFrame_ = 0;
    uint64_t taaSeenFrame_ = 0;   // the frame its anti-aliasing pass was last found in (alpha.32, Capture::taaKept)
    float gameJitterX_ = 0.0f, gameJitterY_ = 0.0f;
    bool taaLeftLogged_ = false;
    // taatone.1 (WatchTone): what the anti-aliasing pass writes into a float image of the 8-bit picture it reads. The
    // squares of the picture are copied before the pass runs, those of its image a frame later, when the next pass
    // reads it as its history: read back on the CPU once the GPU has them.
    struct ToneWatch
    {
        struct Sample
        {
            ComPtr<ID3D11Texture2D> read, wrote;
            uintptr_t output = 0;     // the image the pass wrote: compared, never used
            uint64_t frame = 0;       // the pass's; 0: free
            bool complete = false;    // both copies are on their way
        };
        Sample samples[kToneSamples];
        DXGI_FORMAT from = DXGI_FORMAT_UNKNOWN, to = DXGI_FORMAT_UNKNOWN;
        uint32_t width = 0, height = 0;
        uint64_t nextFrame = 0;
        live_policy::PassToneProof proof;
        live_policy::PassTone logged = live_policy::PassTone::eUnknown;
    };
    ToneWatch tone_;
    // The game's view buffer at its anti-aliasing pass (ue4view.1, ReadView): the pass's slot it was found at and the
    // rows it was found in (kept while they hold), ViewStore::writes at the last look (a copy past it was written
    // since), and this frame's reading. Counts for DescribeView: passes read, of them with the game's camera; slots
    // whose buffer had no copy written since the last pass, or none at all; layouts searched afresh and lost; and, on
    // frames the finder (FindGameJitter) knew an offset too, the two agreeing or not.
    struct ViewRead
    {
        int slot = -1;
        live_policy::UnrealView layout;
        uint64_t lastWritten = 0;
        uint64_t frame = 0;
        live_policy::UnrealView view;
        uint32_t misses = 0;              // passes in a row the known slot gave nothing
        uint64_t reads = 0, cameras = 0, stale = 0, missing = 0, searches = 0, lost = 0, agree = 0, differ = 0;
        bool foundLogged = false, cameraLogged = false, differLogged = false;
        ULONGLONG missLoggedAt = 0;
    };
    ViewRead view_;
    float viewValues_[kViewFloats]{};
    bool ReadView(bool compute, uint32_t width, uint32_t height) noexcept;
    void CompareJitter(float foundX, float foundY) noexcept;
    // Unity's camera at the scene's depth draws (unityview.1, ReadSceneCamera): this frame's cameras with the draws each
    // drew and the buffer each was found in (`frame`: the frame they are of), the camera picked for the frame before
    // (`lastFrame`) and where it was found (`known`, `knownBytes`), and this frame's ClipToPrevClip (`cameraFrame`: the
    // frame it is for). `epoch`: gCameraEpoch at the search's start. Counts for DescribeCamera: batches looked at,
    // batches with a camera, frames with one, of them with ClipToPrevClip, frames with more than one camera, ClipToPrevClips
    // refused, batches whose buffers had no copy or held no camera, copies a bind's offset passed.
    struct CameraTally
    {
        struct Seen
        {
            live_policy::SceneCamera camera;
            uint32_t draws = 0;
            uint32_t bytes = 0;
            const void* buffer = nullptr;   // the first it was found in this frame: compared, never dereferenced
            uint32_t place = 0;          // floats from the buffer's start (camera.offset counts from the bind's offset)
        };
        uint32_t epoch = 0;
        uint64_t frame = 0;
        Seen seen[6];
        uint32_t seenCount = 0;
        live_policy::SceneCamera known;
        uint32_t knownBytes = 0;
        live_policy::SceneCamera last;
        uint64_t lastFrame = 0, pickedFrame = 0, cameraFrame = 0, lookedFrame = 0;
        float camera[11]{};
        uint64_t looks = 0, reads = 0, frames = 0, cameras = 0, several = 0, refused = 0, noCopy = 0, noCamera = 0,
            offsets = 0;
        // unityview.3: frames whose camera was found somewhere else than the frame before's (another buffer size,
        // place or packing), and of the frames with more than one camera, those whose draws tied.
        uint64_t moves = 0, ties = 0;
        // gamecam.1: the picked cameras' jitter (newest at jitterAt - 1), and the offsets the anti-aliasing pass was given
        // from the camera (CameraJitter).
        float jitter[8][2]{};
        uint32_t jitterAt = 0, jitterCount = 0;
        uint64_t taaJitters = 0;
        // Frames looked at in a row without a camera; the times that was said, the bound buffers written out, and
        // whether the next look writes them out.
        uint32_t searchFrames = 0, reports = 0, dumps = 0;
        uint32_t foundLogs = 0;          // "found" lines so far (at most kCameraReports * 2 a run)
        bool dumpPending = false, cameraLogged = false;
        // Copies searched without a camera in them (the buffer and ViewEntry::written), each searched once only.
        const void* searchedBuffer[8]{};
        uint64_t searchedWritten[8]{};
        uint32_t searchedNext = 0;
        // slowspells.1: the buffers the camera is in; whether an eighth of the buffers is looked at a frame; the copies made
        // before some buffers were not copied (one of those may not hold what its buffer does now, and is not read); and
        // the lines said about it.
        live_policy::CameraOwners owners;
        bool turns = false;
        uint64_t copiesBefore = 0;
        uint32_t ownerLogs = 0;
    };
    CameraTally camera_;
    float cameraValues_[kViewFloats]{};
    void ReadSceneCamera(uint32_t draws) noexcept;
    void PickSceneCamera() noexcept;
    void WatchCameraOwners() noexcept;
    bool CameraJitter(float& x, float& y) noexcept;

    // Never reset: frames, keys and generations stay unique across attaches.
    uint64_t frame_ = 1, nextKey_ = 1, generations_ = 0;
    uint32_t loggedReasons_ = 0, pickLogs_ = 0;

    // While no scene depth is picked, where the game's draws went (LogDrawDiagnosis, every kDiagnosisMs): counted in the
    // frame, by what was bound for them; the depth targets TargetOf turned down, the last one with its reason; and the
    // output merger calls the hooks saw. Totals, never reset; the line gives what changed since the one before.
    struct DrawDiagnosis
    {
        uint64_t counted = 0, written = 0, readOnly = 0, untracked = 0, noDepth = 0, binds = 0, rejected = 0;
        // Command lists the immediate context executed, of them those replayed, the draws their notes held, and copies
        // refused because a list drew the segment and ended it itself (d3d11list.1).
        uint64_t lists = 0, replayed = 0, replayedDraws = 0, inList = 0;
        uint32_t rejectedWidth = 0, rejectedHeight = 0, rejectedSamples = 0;
        DXGI_FORMAT rejectedFormat = DXGI_FORMAT_UNKNOWN;
        const char* rejectedWhy = "-";
        // The totals at the last line.
        uint64_t lastAll = 0, lastOther = 0, lastCounted = 0, lastWritten = 0, lastReadOnly = 0, lastUntracked = 0,
            lastNoDepth = 0, lastBinds = 0, lastRejected = 0, lastFrame = 0, lastLists = 0, lastReplayed = 0,
            lastReplayedDraws = 0, lastInList = 0;
        ULONGLONG lastMs = 0;
        uint32_t lines = 0;
    };
    DrawDiagnosis diagnosis_;
    const char* rejectWhy_ = "-";   // why TargetOf last returned -1
    void LogDrawDiagnosis() noexcept;

    void Skip(uint32_t reason) noexcept;
    int FreeSlot(Target* targets, int pick, const int* bound, uint32_t boundCount, live_policy::DepthPicker& picker) noexcept;
    int TargetOf(bool depthKind, ID3D11Resource* resource, uint32_t mip, uint32_t slice, DXGI_FORMAT viewFormat) noexcept;
    int DepthOf(ID3D11DepthStencilView* view, bool& writes) noexcept;
    int VelocityOf(ID3D11RenderTargetView* view) noexcept;
    void FlushDraws() noexcept;
    void Book(uint32_t draws, const D3D11_VIEWPORT* viewport, uint64_t jitter) noexcept;
    void ListExecuting(const ListNotes* notes, ListCapture& captured) noexcept;
    void ListExecuted(const ListCapture& captured) noexcept;
    void Replay(const ListNotes& notes, uint32_t depth) noexcept;
    void Bind(UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth) noexcept;
    void Resync() noexcept;
    bool SceneBound() const noexcept;
    void ReadViewports() noexcept;
    bool MoveViewports(uint64_t offset) noexcept;
    void RestoreViewports() noexcept;
    void ForgetViewports() noexcept;
    void SettleViewports() noexcept;
    void TurnDepth() noexcept;
    bool HoldViewports() noexcept;
    bool SceneQuad() noexcept;
    bool ScenePicture(ID3D11ShaderResourceView* view, const Target& scene) noexcept;
    void ReleaseViewports() noexcept;
    bool ViewportsSet(UINT count, const D3D11_VIEWPORT* viewports) noexcept;
    void ViewportsRead(UINT room, D3D11_VIEWPORT* viewports) const noexcept;
    bool LastColourTarget(ColourTarget& out) noexcept;
    bool OpenRedirect(ID3D11Texture2D* camera, ID3D11Texture2D* upscaled, ID3D11Texture2D* target) noexcept;
    void CloseRedirect() noexcept;
    void FailRedirect(const char* why) noexcept;
    bool EnsureInterfaceTexture() noexcept;
    ID3D11ShaderResourceView* StandInRead(ID3D11Texture2D* texture, ComPtr<ID3D11ShaderResourceView> (&views)[4],
        ID3D11ShaderResourceView* game) noexcept;
    uint32_t SizedTexture(ID3D11Resource* texture, bool bound) noexcept;
    void SettleStretch() noexcept;
    void ForgetWindowReads() noexcept;
    ID3D11RenderTargetView* CameraView(ID3D11RenderTargetView* game) noexcept;
    void TraceBind(char tag, uint32_t width, uint32_t height, DXGI_FORMAT format, bool redirected) noexcept;
    void TraceFlush() noexcept;
    bool RedirectReads(UINT start, UINT count, ID3D11ShaderResourceView* const* views, ID3D11ShaderResourceView** pass) noexcept;
    bool RedirectBind(UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth,
        ID3D11RenderTargetView** passViews, ID3D11DepthStencilView*& passDepth) noexcept;
    ID3D11RenderTargetView* RedirectView(ID3D11RenderTargetView* game) noexcept;
    ID3D11DepthStencilView* RedirectDepthView(ID3D11DepthStencilView* game) noexcept;
    void ScaleRasterizer() noexcept;
    void UnscaleRasterizer() noexcept;
    bool ScissorsSet(UINT count, const D3D11_RECT* rects) noexcept;
    bool RedirectCleared(ID3D11RenderTargetView* view, const FLOAT* colour) noexcept;
    void RedirectDepthCleared(ID3D11DepthStencilView* view, UINT flags, float depth, UINT8 stencil) noexcept;
    bool RedirectDiscarded(ID3D11Resource* resource) noexcept;
    void DepthCleared(ID3D11DepthStencilView* view, float value) noexcept;
    void Discarded(ID3D11Resource* resource) noexcept;
    void EndDepthSegment(int index, const char* why, bool last) noexcept;
    void EndVelocitySegment(int index, const char* why, bool last) noexcept;
    void CopyWhole(ID3D11Resource* to, ID3D11Resource* from, uint32_t subresource, const D3D11_BOX* box = nullptr) noexcept;
    void CopyDepth(const Target& source, uint32_t draws, const JitterUse& jitter, const char* why, DepthChannel& channel) noexcept;
    void CopyVelocity(const Target& source, const char* why, bool probe = false) noexcept;
    void Publish(Shared& shared, const ComPtr<ID3D11Texture2D>& texture, HANDLE handle, uint32_t width, uint32_t height,
        DXGI_FORMAT format) noexcept;
    void Retire(HANDLE handle) noexcept;
    void CloseRetired(bool all) noexcept;
    bool EnsureSharedDepth(DepthChannel& channel, uint32_t width, uint32_t height) noexcept;
    bool ConvertDepth(DepthChannel& channel) noexcept;
    void DispatchImmediate(ID3D11ComputeShader* shader, ID3D11Buffer* params, ID3D11ShaderResourceView* source, ID3D11UnorderedAccessView* target,
        uint32_t width, uint32_t height, ID3D11Texture2D* scratch, ID3D11Texture2D* shared) noexcept;
    bool NarrowVelocity(const Target& source, const live_policy::SceneRegion& region) noexcept;
    bool ConvertDepthImmediate(DepthChannel& channel, ID3D11ShaderResourceView* source, ID3D11UnorderedAccessView* target, uint32_t width,
        uint32_t height) noexcept;
    void Picked(bool depthKind, uint64_t key) noexcept;
    void CloseStats() noexcept;
    void Snapshot() noexcept;
    bool CaptureFrame(Capture& out) noexcept;
    void EndFrame() noexcept;
    bool OfferGameInput(const GameInput& in, const char*& why) noexcept;   // V1.8 game inputs
    // The frame the game handed XeSS its depth and vectors in, and what it declared with them.
    uint64_t gameFrame_ = 0;
    GameInput game_{};
    void Describe(char* text, size_t count) const noexcept;
    void DescribeRedirect(char* text, size_t count) const noexcept;
    void NoteDrawn() noexcept;
    bool GameEffectDraw(uint32_t asked, TaaPending* pending) noexcept;
    bool GameEffectDispatch(uint32_t asked, RunPass run, void* call, uint32_t groupsX, uint32_t groupsY,
        TaaPending* pending) noexcept;
    void CopyTone(ComPtr<ID3D11Texture2D>& to, ID3D11Resource* from, DXGI_FORMAT format, uint32_t width, uint32_t height) noexcept;
    void ReadTone() noexcept;
    live_policy::PassTone WatchTone(uint32_t picture, const live_policy::EffectRead* reads, uint32_t readCount,
        const ComPtr<ID3D11Resource>* readTextures, const bool* readWhole, const live_policy::EffectWrite& write) noexcept;
    void TakeConstants(bool compute) noexcept;
    void ReadConstants() noexcept;
    bool ConstantsInRow(uint64_t last, uint32_t frames) const noexcept;
    void CheckGameJitter(const TaaConstants::Entry& entry) noexcept;
    bool PredictGameJitter(float& x, float& y) const noexcept;
    void LogConstants(uint64_t last) const noexcept;
    void Release() noexcept;
};

// Allocated at the first Attach and never destroyed: no COM releases at process exit.
std::atomic<State*> gState{nullptr};

// The lock, and the mark that keeps our own calls on the context out of the hooks.
class Locked
{
public:
    Locked() noexcept { ++tInside; AcquireSRWLockExclusive(&gLock); }
    ~Locked() { ReleaseSRWLockExclusive(&gLock); --tInside; }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
};

// Under gLock: the state while a context is attached.
State* Live() noexcept
{
    State* const state = gState.load(std::memory_order_acquire);
    return state && state->attached_ ? state : nullptr;
}

void State::Skip(uint32_t reason) noexcept
{
    tracking_.reasons |= reason;
    if (loggedReasons_ & reason) return;
    loggedReasons_ |= reason;
    LogLine(L"skip reason=%hs", SkipName(reason));
}

// A slot for a target seen for the first time: a free one, else the one unused longest that nothing depends on.
int State::FreeSlot(Target* targets, int pick, const int* bound, uint32_t boundCount, live_policy::DepthPicker& picker) noexcept
{
    int oldest = -1;
    for (int index = 0; index < kMaxTargets; ++index)
    {
        if (!targets[index].texture) return index;
        if (index == pick || targets[index].seenFrame == frame_) continue;
        bool held = false;
        for (uint32_t entry = 0; entry < boundCount; ++entry) held = held || bound[entry] == index;
        if (held) continue;
        if (oldest < 0 || targets[index].seenFrame < targets[oldest].seenFrame) oldest = index;
    }
    if (oldest < 0)
    {
        Skip(kSkipTableFull);
        return -1;
    }
    picker.Forget(targets[oldest].key);
    targets[oldest] = Target{};
    return oldest;
}

// The tracked target behind a resource the game is using in this call. -1: not a scene-sized target of this kind.
int State::TargetOf(bool depthKind, ID3D11Resource* resource, uint32_t mip, uint32_t slice, DXGI_FORMAT viewFormat) noexcept
{
    if (!resource) return -1;
    Tracking& t = tracking_;
    Target* const targets = depthKind ? t.depth : t.velocity;
    for (int index = 0; index < kMaxTargets; ++index)
    {
        Target& known = targets[index];
        if (known.texture.Get() != resource || known.mip != mip || known.slice != slice) continue;
        known.seenFrame = frame_;
        if (!depthKind && known.format != viewFormat)
        {
            known.format = viewFormat;
            known.rank = live_policy::VelocityRank(viewFormat);
        }
        return index;
    }

    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    {
        rejectWhy_ = "not_2d";
        return -1;
    }
    ID3D11Texture2D* const texture = static_cast<ID3D11Texture2D*>(resource);
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    // A depth target turned down: the last one is named in the diagnosis line, with its reason.
    const auto refuse = [&](const char* why) {
        rejectWhy_ = why;
        if (depthKind)
        {
            DrawDiagnosis& d = diagnosis_;
            ++d.rejected;
            d.rejectedWidth = desc.Width;
            d.rejectedHeight = desc.Height;
            d.rejectedSamples = desc.SampleDesc.Count;
            d.rejectedFormat = desc.Format;
            d.rejectedWhy = why;
        }
        return -1;
    };
    if (mip >= desc.MipLevels || slice >= desc.ArraySize) return refuse("mip_slice");
    const uint32_t width = (std::max)(1u, desc.Width >> mip), height = (std::max)(1u, desc.Height >> mip);
    if (!live_policy::SceneSized(width, height, outputWidth_, outputHeight_)) return refuse("not_scene_sized");
    if (depthKind && !live_policy::DepthFormat(desc.Format)) return refuse("format");
    if (!depthKind && desc.SampleDesc.Count > 1)
    {
        Skip(kSkipVelocityMsaa);
        return refuse("msaa");
    }
    const int slot = depthKind
        ? FreeSlot(t.depth, t.mainDepth, &t.boundDepth, t.boundDepth >= 0 ? 1u : 0u, t.depthPicker)
        : FreeSlot(t.velocity, t.mainVelocity, t.boundVelocity, t.boundVelocityCount, t.velocityPicker);
    if (slot < 0) return refuse("table_full");
    // What a list being replayed drew into this slot, or left bound when it ended, was another target's.
    (depthKind ? listDrawnDepth_ : listDrawnVelocity_) &= ~(1u << slot);
    if (!depthKind) t.heldVelocity &= ~(1u << slot);
    Target& fresh = targets[slot];
    fresh.texture = texture;
    fresh.key = nextKey_++;
    fresh.seenFrame = frame_;
    fresh.mip = mip;
    fresh.slice = slice;
    fresh.subresource = mip + slice * desc.MipLevels;
    fresh.width = width;
    fresh.height = height;
    fresh.samples = desc.SampleDesc.Count;
    fresh.quality = desc.SampleDesc.Quality;
    fresh.format = depthKind ? desc.Format : viewFormat;
    fresh.rank = depthKind ? 0 : live_policy::VelocityRank(viewFormat);
    return slot;
}

int State::DepthOf(ID3D11DepthStencilView* view, bool& writes) noexcept
{
    Tracking& t = tracking_;
    for (int index = 0; index < kMaxTargets; ++index)
        if (t.depth[index].view.Get() == view)
        {
            t.depth[index].seenFrame = frame_;
            writes = t.depth[index].viewWrites;
            return index;
        }
    D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
    view->GetDesc(&viewDesc);
    writes = !(viewDesc.Flags & D3D11_DSV_READ_ONLY_DEPTH);
    uint32_t mip = 0, slice = 0;
    switch (viewDesc.ViewDimension) {
    case D3D11_DSV_DIMENSION_TEXTURE2D: mip = viewDesc.Texture2D.MipSlice; break;
    case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
        mip = viewDesc.Texture2DArray.MipSlice;
        slice = viewDesc.Texture2DArray.FirstArraySlice;
        break;
    case D3D11_DSV_DIMENSION_TEXTURE2DMS: break;
    case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY: slice = viewDesc.Texture2DMSArray.FirstArraySlice; break;
    default:
        rejectWhy_ = "view_dimension";
        return -1;
    }
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    const int found = TargetOf(true, resource.Get(), mip, slice, viewDesc.Format);
    if (found >= 0)
    {
        t.depth[found].view = view;
        t.depth[found].viewWrites = writes;
    }
    return found;
}

int State::VelocityOf(ID3D11RenderTargetView* view) noexcept
{
    Tracking& t = tracking_;
    for (int index = 0; index < kMaxTargets; ++index)
        if (t.velocity[index].view.Get() == view)
        {
            t.velocity[index].seenFrame = frame_;
            return index;
        }
    D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
    view->GetDesc(&viewDesc);
    // Nearly every colour target stops here, without its resource being touched.
    if (!live_policy::VelocityRank(viewDesc.Format)) return -1;
    uint32_t mip = 0, slice = 0;
    switch (viewDesc.ViewDimension) {
    case D3D11_RTV_DIMENSION_TEXTURE2D: mip = viewDesc.Texture2D.MipSlice; break;
    case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
        mip = viewDesc.Texture2DArray.MipSlice;
        slice = viewDesc.Texture2DArray.FirstArraySlice;
        break;
    case D3D11_RTV_DIMENSION_TEXTURE2DMS: break;
    case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY: slice = viewDesc.Texture2DMSArray.FirstArraySlice; break;
    default: return -1;
    }
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    const int found = TargetOf(false, resource.Get(), mip, slice, viewDesc.Format);
    if (found >= 0) t.velocity[found].view = view;
    return found;
}

// The draws counted since the targets last changed go to the targets that were bound while they ran. Whatever changes
// the context's viewports hands the draws over first, so these all ran through what it holds now.
void State::FlushDraws() noexcept
{
    Book(gPendingDraws.exchange(0, std::memory_order_relaxed), nullptr, movedMask_ ? movedBy_ : 0);
}

// `draws` went to the targets bound now (the immediate context's, or a replayed list's). `viewport`: the first one they
// ran through (null: the immediate context's, which it holds now); `jitter`: the offset they were moved by (PackJitter).
void State::Book(uint32_t draws, const D3D11_VIEWPORT* viewport, uint64_t jitter) noexcept
{
    Tracking& t = tracking_;
    if (!draws || !t.frameOpen) return;
    DrawDiagnosis& d = diagnosis_;
    d.counted += draws;
    if (replaying_) d.replayedDraws += draws;
    if (t.boundDepth >= 0) (t.boundDepthWrites ? d.written : d.readOnly) += draws;
    else if (t.boundDepthUntracked) d.untracked += draws;
    else d.noDepth += draws;
    if (gEffects.load(std::memory_order_relaxed)) NoteDrawn();
    // LastColourTarget: the view these draws went to. The context (or the replayed list's notes) still holds it, so it
    // is alive to be referenced.
    if (boundColour_ && drawnColour_.Get() != boundColour_) drawnColour_ = boundColour_;
    if (t.boundDepth >= 0 && t.boundDepthWrites)
    {
        Target& bound = t.depth[t.boundDepth];
        bound.frameDraws += draws;
        bound.segmentDraws += draws;
        bound.seenFrame = frame_;
        bound.jitter.Add(draws, jitter);
        if (t.boundDepth == t.mainDepth) NoteRegion(draws, viewport);
        if (replaying_) listDrawnDepth_ |= 1u << t.boundDepth;
        // Unity's camera (unityview.1): what the vertex shader has bound now is what these draws ran with. A replayed
        // list's draws ran with what the list bound, which the context does not hold now.
        if (t.boundDepth == t.mainDepth && !replaying_ && gCameraRead.load(std::memory_order_acquire)) ReadSceneCamera(draws);
    }
    for (uint32_t entry = 0; entry < t.boundVelocityCount; ++entry)
    {
        Target& bound = t.velocity[t.boundVelocity[entry]];
        bound.frameDraws += draws;
        bound.segmentDraws += draws;
        bound.seenFrame = frame_;
        if (replaying_) listDrawnVelocity_ |= 1u << t.boundVelocity[entry];
    }
}

// The viewport the scene's depth draws ran through (alpha.29), counted with them: the context's first, which these
// draws ran through, or the one a replayed list noted. Four a frame are told apart; more than that, the first four count.
void State::NoteRegion(uint32_t draws, const D3D11_VIEWPORT* given) noexcept
{
    if (regionsFrame_ != frame_)
    {
        for (RegionCount& entry : regions_) entry = RegionCount{};
        regionsFrame_ = frame_;
    }
    D3D11_VIEWPORT viewport{};
    if (given) viewport = *given;
    else
    {
        UINT count = 1;
        immediate_->RSGetViewports(&count, &viewport);
    }
    if (!(viewport.Width > 0.0f) || !(viewport.Height > 0.0f)) return;
    for (RegionCount& entry : regions_)
        if (entry.draws && entry.viewport.TopLeftX == viewport.TopLeftX && entry.viewport.TopLeftY == viewport.TopLeftY
            && entry.viewport.Width == viewport.Width && entry.viewport.Height == viewport.Height)
        {
            entry.draws += draws;
            return;
        }
    for (RegionCount& entry : regions_)
        if (!entry.draws)
        {
            entry.viewport = viewport;
            entry.draws = draws;
            return;
        }
}

// The part of a width x height target the scene was drawn in this frame: the viewport most of its depth draws ran
// through (live_policy::RegionOf). The whole target when none was counted this frame.
live_policy::SceneRegion State::FrameRegion(uint32_t width, uint32_t height) const noexcept
{
    // Explicit game inputs already describe their entire textures.
    if (gameFrame_ == frame_) return {width,height};
    const RegionCount* best = nullptr;
    if (regionsFrame_ == frame_)
        for (const RegionCount& entry : regions_)
            if (entry.draws && (!best || entry.draws > best->draws)) best = &entry;
    if (!best) return live_policy::RegionOf(0.0f, 0.0f, float(width), float(height), width, height);
    bool unique = best->draws >= live_policy::kMinSceneDraws;
    for (const RegionCount& other : regions_)
        if (&other != best && other.draws && other.draws >= (best->draws + 3) / 4) unique = false;
    // gameprofile.5: Creation Engine cuts its scene's viewport to a pixel less than the part it shows.
    const bool cut = gMotionFamily.load(std::memory_order_acquire) == engine_motion::Family::eCreation;
    const float w = cut ? creation_policy::WholePart(best->viewport.Width) : best->viewport.Width;
    const float h = cut ? creation_policy::WholePart(best->viewport.Height) : best->viewport.Height;
    return live_policy::RegionOf(best->viewport.TopLeftX, best->viewport.TopLeftY, w, h,
        width, height, unique);
}

// The output merger's targets as a call is about to set them. The views are the caller's, alive for this call.
void State::Bind(UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth) noexcept
{
    Tracking& t = tracking_;
    ID3D11RenderTargetView* now[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    if (views)
        for (UINT slot = 0; slot < count && slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) now[slot] = views[slot];
    ++diagnosis_.binds;
    // Engines set the same targets again and again.
    if (t.lastValid && t.lastDsv == depth && !std::memcmp(t.lastRtv, now, sizeof(now))) return;
    FlushDraws();
    boundColour_ = now[0];
    int depthIndex = -1;
    bool writes = false;
    if (depth) depthIndex = DepthOf(depth, writes);
    t.boundDepthUntracked = depth && depthIndex < 0;
    if (!replaying_) {
        bool single = !depth || BesideScene(depthIndex);
        for (uint32_t i = 1; i < std::size(now); ++i) if (now[i]) single = false;
        OutputBind(now[0],single);
    }

    int velocity[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    uint32_t velocityCount = 0;
    for (ID3D11RenderTargetView* view : now)
    {
        if (!view) continue;
        const int found = VelocityOf(view);
        if (found < 0) continue;
        bool listed = false;
        for (uint32_t entry = 0; entry < velocityCount; ++entry) listed = listed || velocity[entry] == found;
        if (!listed) velocity[velocityCount++] = found;
    }
    // A velocity candidate that leaves the output merger: its write segment ends here. Where a command list ended
    // (listBoundary_), its targets leave with it, and the next list may well draw on into them (an engine splits a pass
    // over lists recorded side by side): their segments stay open, held, until draws go elsewhere or Present.
    uint32_t leaving = 0, back = 0;
    for (uint32_t entry = 0; entry < t.boundVelocityCount; ++entry)
    {
        const int was = t.boundVelocity[entry];
        bool still = false;
        for (uint32_t other = 0; other < velocityCount; ++other) still = still || velocity[other] == was;
        if (!still) leaving |= 1u << was;
    }
    for (uint32_t entry = 0; entry < velocityCount; ++entry) back |= 1u << velocity[entry];
    if (listBoundary_)
    {
        t.heldVelocity |= leaving;
        leaving = 0;
    }
    else
    {
        leaving |= t.heldVelocity & ~back;
        t.heldVelocity = 0;
    }
    for (int index = 0; index < kMaxTargets && leaving; ++index)
        if (leaving & (1u << index)) EndVelocitySegment(index, "unbind", false);
    t.boundDepth = depthIndex;
    t.boundDepthWrites = writes;
    std::memcpy(t.boundVelocity, velocity, sizeof(velocity));
    t.boundVelocityCount = velocityCount;
    std::memcpy(t.lastRtv, now, sizeof(now));
    t.lastDsv = depth;
    t.lastValid = true;
}

// screenlayers.2: whether the depth target the back buffer is bound with (`depth`: its index, -1 one that is not followed)
// is an interface's and not the scene's. Unity binds one there for its interface's masks: none of the 12 Unity games in
// one report (22 Dec) had the picture before the interface kept, and Krypta FM's subtitles flickered in the
// generated frames. Only where this frame's scene was drawn into a depth target of its own, another one: what a game
// draws straight into the back buffer, over a flat background, may be its scene (a 2D game's characters).
bool State::BesideScene(int depth) const noexcept
{
    const Tracking& t = tracking_;
    return t.mainDepth >= 0 && depth != t.mainDepth && t.depth[t.mainDepth].texture
        && t.depth[t.mainDepth].frameDraws >= live_policy::kMinSceneDraws;
}

// A draw of the game's into the back buffer: the finished picture, or its interface over it (layers::Sequence). Before
// the interface's first draw the picture is copied.
void State::OutputDraw(uint32_t count, uint32_t instances) noexcept
{
    if (!boundOutput_ || redirect_.open || replaying_) { overlay_.Clear(); return; }
    UINT n = 1;
    D3D11_VIEWPORT viewport{};
    immediate_->RSGetViewports(&n, &viewport);
    if (n != 1 || !layers::Full(viewport,outputWidth_,outputHeight_)) {
        overlay_.Clear();
        splitWhy_ = "part_of_the_window";
        return;
    }
    ComPtr<ID3D11BlendState> blend;
    UINT mask = 0;
    immediate_->OMGetBlendState(&blend,nullptr,&mask);
    layers::Draw kind = layers::Draw::Opaque;
    if (blend) {
        D3D11_BLEND_DESC desc{};
        blend->GetDesc(&desc);
        const auto& first = desc.RenderTarget[0];
        // It writes no colour (an interface's mask, into the stencil): the picture stays as it is.
        if (!(first.RenderTargetWriteMask & 7u)) return;
        if (desc.AlphaToCoverageEnable || (first.RenderTargetWriteMask & 7u) != 7u) kind = layers::Draw::Unknown;
        else if (first.BlendEnable) {
            const bool alpha = first.BlendOp == D3D11_BLEND_OP_ADD && first.DestBlend == D3D11_BLEND_INV_SRC_ALPHA
                && (first.SrcBlend == D3D11_BLEND_SRC_ALPHA || first.SrcBlend == D3D11_BLEND_ONE);
            kind = alpha ? layers::Draw::Alpha : layers::Draw::Unknown;
        }
    }
    if (!(mask & 1)) kind = layers::Draw::Unknown;
    const layers::Step step = overlay_.Observe(boundOutput_,kind,count,instances);
    if (step == layers::Step::Cancel) splitWhy_ = overlay_.scene ? "no_interface_drawn" : "other_draws";
    if (step != layers::Step::Save) return;
    splitWhy_ = "not_copied";
    ComPtr<ID3D11RenderTargetView> actual;
    immediate_->OMGetRenderTargets(1,&actual,nullptr);
    if (!actual || actual.Get() != boundColour_) return;
    ComPtr<ID3D11Resource> resource;
    actual->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || reinterpret_cast<uintptr_t>(resource.Get()) != boundOutput_ || FAILED(resource.As(&texture)) || !texture) return;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const auto format = layers::Storage(desc.Format);
    if (format == DXGI_FORMAT_UNKNOWN || desc.Width != outputWidth_ || desc.Height != outputHeight_
        || desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1) return;
    if (!beforeUi_.texture || beforeUi_.width != desc.Width || beforeUi_.height != desc.Height || beforeUi_.format != format) {
        ComPtr<ID3D11Texture2D> saved;
        HANDLE handle = nullptr;
        if (!CreateShared(device_.Get(),desc.Width,desc.Height,format,D3D11_BIND_SHADER_RESOURCE,saved,handle)) return;
        Publish(beforeUi_,saved,handle,desc.Width,desc.Height,format);
    }
    CopyWhole(beforeUi_.texture.Get(),texture.Get(),0);
    overlay_.saved = true;
}

void State::OutputPresented(ID3D11Texture2D* target, Capture* present) noexcept
{
    const auto id = reinterpret_cast<uintptr_t>(target);
    splitShown_ = overlay_.Complete(id) ? "yes" : splitWhy_;
    splitWhy_ = "back_buffer_not_drawn";
    if (present) present->beforeUi = {};
    if (present && target && overlay_.Complete(id) && beforeUi_.texture)
        present->beforeUi = {beforeUi_.handle,beforeUi_.generation,beforeUi_.width,beforeUi_.height,beforeUi_.format};
    if (target && !KnownOutput(target)) displayed_[nextDisplay_++ % std::size(displayed_)] = id;
    overlay_.Clear();
}

// The output merger's targets as the context itself reports them: after a call that replaced its whole state, and
// once a frame (a flip-model Present unbinds the back buffer without a call the hooks see).
void State::Resync() noexcept
{
    ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* depth = nullptr;
    immediate_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, views, &depth);
    tracking_.lastValid = false;
    Bind(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, views, depth);
    for (ID3D11RenderTargetView* view : views)
        if (view) view->Release();
    if (depth) depth->Release();
}

// ---- deferred contexts: a command list's notes, replayed where the immediate context runs it (d3d11list.1) ----
// Just before the list runs, once the draws the immediate context made before it are booked; null: a list nobody saw
// recording (made before the attach, or on a body no hook is on). Everything the notes say goes through the paths the
// immediate context's own calls take, so the pickers, segments and copies are the same. A copy taken on the way lands
// on the GPU before the list: right for a target the list drew nothing into up to that point, and Book marks the
// others (EndDepthSegment). After the list OnStateReplaced reads the immediate context's targets again: a velocity
// target the list left bound keeps its segment open (Bind), so draws the next lists add to it count in the same segment,
// which ends, with all of them on the GPU, where draws go elsewhere (before that list runs) or at Present.
void State::ListExecuting(const ListNotes* notes, ListCapture& captured) noexcept
{
    Tracking& t = tracking_;
    overlay_.Clear();  // a deferred list may overwrite any part of the displayed image
    ++diagnosis_.lists;
    if (t.frameOpen) ++t.lists;
    if (!notes || notes->overflowed || notes->epoch != gEpoch.load(std::memory_order_acquire)) return;
    captured.epoch = notes->epoch;
    captured.frame = frame_;
    recording_ = &captured;
    ++diagnosis_.replayed;
    if (t.frameOpen) ++t.listsReplayed;
    replaying_ = true;
    listDrawnDepth_ = listDrawnVelocity_ = 0;
    Replay(*notes, 0);
    replaying_ = false;
    saved_ = nullptr;
    recording_ = nullptr;
}

void State::ListExecuted(const ListCapture& captured) noexcept
{
    if (!tracking_.frameOpen || captured.epoch != gEpoch.load(std::memory_order_acquire) || captured.frame != frame_) return;
    const Target& d = captured.depth;
    const Target& v = captured.velocity;
    if (d.texture && tracking_.mainDepth >= 0 && d.key == tracking_.depth[tracking_.mainDepth].key)
        CopyDepth(d, d.segmentDraws, d.jitter, "list_clear", primary_);
    if (v.texture && tracking_.mainVelocity >= 0 && v.key == tracking_.velocity[tracking_.mainVelocity].key)
        CopyVelocity(v, "list_leave");
}

// `depth`: lists in which this one was executed (a deferred context may execute a list too, inside the one it records).
void State::Replay(const ListNotes& notes, uint32_t depth) noexcept
{
    const size_t objectCount = notes.objects.size();
    const auto object = [&](size_t at) noexcept -> IUnknown* { return at < objectCount ? notes.objects[at].Get() : nullptr; };
    for (const NoteEvent& event : notes.events)
        switch (event.kind) {
        case NoteKind::eBind:
        {
            ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            const UINT count = (std::min)(event.count, UINT(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT));
            for (UINT slot = 0; slot < count; ++slot)
                views[slot] = static_cast<ID3D11RenderTargetView*>(object(size_t(event.first) + slot));
            Bind(count, views, static_cast<ID3D11DepthStencilView*>(object(size_t(event.first) + count)));
            break;
        }
        case NoteKind::eDraws:
        {
            D3D11_VIEWPORT viewport{};
            viewport.TopLeftX = event.area[0];
            viewport.TopLeftY = event.area[1];
            viewport.Width = event.area[2];
            viewport.Height = event.area[3];
            viewport.MaxDepth = 1.0f;
            // Nothing a deferred context records is moved by SetJitter.
            Book(event.count, &viewport, 0);
            break;
        }
        case NoteKind::eClearDepth:
            saved_ = event.count ? static_cast<ID3D11Texture2D*>(object(size_t(event.first) + 1)) : nullptr;
            if (IUnknown* const view = object(event.first)) DepthCleared(static_cast<ID3D11DepthStencilView*>(view), event.value);
            saved_ = nullptr;
            break;
        case NoteKind::eLeaving:
        case NoteKind::eDiscard:
            saved_ = event.count ? static_cast<ID3D11Texture2D*>(object(size_t(event.first) + 1)) : nullptr;
            Discarded(static_cast<ID3D11Resource*>(object(event.first)));
            saved_ = nullptr;
            break;
        case NoteKind::eExecute:
            if (const auto* const inner = static_cast<const ListNotes*>(object(event.first)))
                if (!inner->overflowed && depth < kMaxNesting) Replay(*inner, depth + 1);
            break;
        }
}

// ---- SetJitter: the rasteriser's viewports ----
// Whether draws now go to the scene's depth target, on a device where a moved viewport does what SetJitter says.
bool State::SceneBound() const noexcept
{
    const Tracking& t = tracking_;
    // depthBlock_: no depth is handed over on this device, so there is nothing an offset would be for. One of its
    // reasons is a feature level below 11_0, where a viewport's fractional origin is not honoured either.
    return !depthBlock_ && t.mainDepth >= 0 && t.boundDepth == t.mainDepth;
}

// A viewport that covers the scene's whole target: origin within half a pixel, size within one. Split screens,
// portraits and atlas cells drawn into the same target stay where the game put them.
bool CoversTarget(const D3D11_VIEWPORT& viewport, const Target& target) noexcept
{
    return std::fabs(viewport.TopLeftX) <= 0.5f && std::fabs(viewport.TopLeftY) <= 0.5f
        && std::fabs(viewport.Width - float(target.width)) <= 1.0f && std::fabs(viewport.Height - float(target.height)) <= 1.0f;
}

// The game's viewports as the context reports them. Only while it holds none of ours.
void State::ReadViewports() noexcept
{
    UINT count = kMaxViewports;
    D3D11_VIEWPORT held[kMaxViewports]{};
    immediate_->RSGetViewports(&count, held);
    viewportCount_ = (std::min)(uint32_t(count), kMaxViewports);
    std::memcpy(viewports_, held, sizeof(viewports_));
    viewportsKnown_ = true;
}

// Puts the game's viewports on the context with the ones that cover the scene's target moved by `offset`. False:
// none covers it, and the context holds the game's own (or the caller is about to pass the game's call on).
bool State::MoveViewports(uint64_t offset) noexcept
{
    if (!viewportsKnown_) ReadViewports();
    const Target& scene = tracking_.depth[tracking_.mainDepth];
    float x = 0.0f, y = 0.0f;
    UnpackJitter(offset, x, y);
    D3D11_VIEWPORT moved[kMaxViewports]{};
    uint32_t mask = 0, count = 0;
    for (uint32_t index = 0; index < viewportCount_; ++index)
    {
        moved[index] = viewports_[index];
        if (!CoversTarget(moved[index], scene)) continue;
        moved[index].TopLeftX += x;
        moved[index].TopLeftY += y;
        mask |= 1u << index;
        ++count;
    }
    if (!mask)
    {
        RestoreViewports();
        return false;
    }
    FlushDraws();   // the draws so far ran through what the context held until now
    immediate_->RSSetViewports(viewportCount_, moved);
    movedMask_ = mask;
    movedBy_ = offset;
    tracking_.movedViewports += count;
    return true;
}

// The game's own viewports back on the context.
void State::RestoreViewports() noexcept
{
    if (!movedMask_) return;
    FlushDraws();
    immediate_->RSSetViewports(viewportCount_, viewports_);
    movedMask_ = 0;
    movedBy_ = 0;
}

// A call replaced the context's state: what the rasteriser holds now is neither ours nor what was remembered.
void State::ForgetViewports() noexcept
{
    FlushDraws();
    viewportsKnown_ = false;
    viewportCount_ = 0;
    movedMask_ = 0;
    movedBy_ = 0;
    // Nor is it the redirect's scaled form any more.
    redirect_.viewportsScaled = false;
    redirect_.scissorsScaled = false;
    redirect_.scissorsKnown = false;
}

// Where the output merger's targets changed, and once a frame: moved viewports while the scene's depth target is
// bound and an offset is set, the game's own otherwise. The offset is read here, so a new one takes hold at the first
// of these calls after SetJitter.
void State::SettleViewports() noexcept
{
    if (swapping_) return;
    const uint64_t offset = gJitter.load(std::memory_order_acquire);
    if (offset && SceneBound())
    {
        if (!movedMask_ || movedBy_ != offset) MoveViewports(offset);
        return;
    }
    RestoreViewports();
    // OpenRedirect's window keeps the game's viewports known; it puts the hooks back when it closes.
    if (offset || redirect_.open) return;
    // Off, and the context holds the game's own again: the viewport hooks go back to passing every call on, so what
    // the game sets from here on is not seen. Ordered against SetJitter's two stores: an offset stored meanwhile is
    // found by the load below, or its own store of the flag comes after this one.
    viewportsKnown_ = false;
    gJitterLive.store(false, std::memory_order_seq_cst);
    if (gJitter.load(std::memory_order_seq_cst)) gJitterLive.store(true, std::memory_order_seq_cst);
}

// Whether a view shows a picture of the scene: colours, drawn by the game, the size of the scene's target. Answered from
// a small table while the frame lasts: a scene can have hundreds of quads. A view that took a released one's address
// within a frame gets the other's answer for that frame.
bool State::ScenePicture(ID3D11ShaderResourceView* view, const Target& scene) noexcept
{
    SeenView& seen = seenViews_[(reinterpret_cast<uintptr_t>(view) >> 4) % std::size(seenViews_)];
    if (seen.view == view && seen.frame == frame_ && seen.scene == scene.key) return seen.picture;
    seen = SeenView{view, frame_, scene.key, false};
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    view->GetDesc(&desc);
    UINT mip = 0;
    switch (desc.ViewDimension)
    {
    case D3D11_SRV_DIMENSION_TEXTURE2D: mip = desc.Texture2D.MostDetailedMip; break;
    case D3D11_SRV_DIMENSION_TEXTURE2DARRAY: mip = desc.Texture2DArray.MostDetailedMip; break;
    case D3D11_SRV_DIMENSION_TEXTURE2DMS: case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY: break;
    default: return false;
    }
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource.As(&texture)) || !texture || mip >= 16) return false;
    D3D11_TEXTURE2D_DESC size{};
    texture->GetDesc(&size);
    const auto near1 = [](uint32_t a, uint32_t b) { return a <= b + 1 && b <= a + 1; };
    seen.picture = (size.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS)) != 0
        && census_policy::PictureFormat(size.Format)
        && near1(size.Width >> mip, scene.width) && near1(size.Height >> mip, scene.height);
    return seen.picture;
}

// A draw shaped like a full-screen pass, with the scene's depth bound: whether it is one of the scene's own quads
// (census_policy::SceneQuad). Those move with the rest of the scene. Left where the game put them they stand still while
// DLSS is told the picture moved, and shake (reported of Jalopy's road markings).
// Not told apart: a quad drawn while a picture of the scene is bound, for its own shader (refraction) or left there by
// an earlier draw. It is held as every such draw was before; quads_reading_picture in the log counts them.
bool State::SceneQuad() noexcept
{
    const Tracking& t = tracking_;
    if (t.boundDepth < 0) return false;
    D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);   // what no state object stands for
    ComPtr<ID3D11DepthStencilState> state;
    immediate_->OMGetDepthStencilState(&state, nullptr);
    if (state) state->GetDesc(&desc);
    const D3D11_COMPARISON_FUNC func = desc.DepthFunc;
    const bool compares = desc.DepthEnable && (func == D3D11_COMPARISON_LESS || func == D3D11_COMPARISON_LESS_EQUAL
        || func == D3D11_COMPARISON_GREATER || func == D3D11_COMPARISON_GREATER_EQUAL || func == D3D11_COMPARISON_EQUAL);
    if (!compares) return false;
    ID3D11ShaderResourceView* views[kQuadReads]{};
    immediate_->PSGetShaderResources(0, kQuadReads, views);
    bool reads = false;
    for (ID3D11ShaderResourceView* const view : views)
    {
        if (!view) continue;
        reads = reads || ScenePicture(view, t.depth[t.boundDepth]);
        view->Release();
    }
    if (reads) gReadingQuads.fetch_add(1, std::memory_order_relaxed);
    return census_policy::SceneQuad(compares, reads);
}

// A draw shaped like a full-screen pass (census_policy::FullscreenDraw: a triangle or a quad, one instance) that is one
// (SceneQuad), while the context holds the scene's viewports moved: it goes through the game's own. Such a pass reads
// an image of the scene through its texture coordinates (Subnautica runs four with the scene's depth bound, after its
// geometry); moved, it would move the picture again by the offset, and the image DLSS reads would be moved by a
// multiple of the offset it is told: a still picture shakes. A camera's projection jitter moves the geometry alone,
// which is what this keeps.
// True: the draw goes on through the game's own viewports, and ReleaseViewports puts the moved ones back after it.
// The draw is no part of the depth's draws (the picker counts it all the same: PickDraws), but the colour target it
// goes to is the frame's latest all the same (LastColourTarget): Subnautica's last such pass writes the camera's
// finished image into a texture of its own, and left out, the scene event took the texture before it on every frame
// with an offset, so DLSS read the wrong image and the game's interface went into the camera's real one at the camera's
// size; that frame then missed the screen, its next frame went without an offset and found the right texture, and the
// offset came and went with every frame.
bool State::HoldViewports() noexcept
{
    if (!movedMask_ || swapping_) return false;
    if (SceneQuad())
    {
        gSceneQuads.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    FlushDraws();   // the draws so far ran through the moved viewports
    if (tracking_.frameOpen && tracking_.boundDepth >= 0 && tracking_.boundDepthWrites)
        ++tracking_.depth[tracking_.boundDepth].heldDraws;
    if (boundColour_ && tracking_.frameOpen && drawnColour_.Get() != boundColour_) drawnColour_ = boundColour_;
    heldBy_ = movedBy_;
    immediate_->RSSetViewports(viewportCount_, viewports_);
    movedMask_ = 0;
    movedBy_ = 0;
    return true;
}

void State::ReleaseViewports() noexcept
{
    const uint64_t offset = heldBy_;
    heldBy_ = 0;
    if (!offset || swapping_ || !SceneBound()) return;
    MoveViewports(offset);
}

// The game's RSSetViewports, before it goes on. True: it went on from here, with the scene's viewports moved.
bool State::ViewportsSet(UINT count, const D3D11_VIEWPORT* viewports) noexcept
{
    if (swapping_) return false;
    if (count > kMaxViewports || (count && !viewports))
    {
        // Not a call the runtime takes as it stands. The game's own go back first, and whatever the context holds
        // after the call is read back when it is needed.
        RestoreViewports();
        viewportsKnown_ = false;
        viewportCount_ = 0;
        return false;
    }
    FlushDraws();   // the draws so far ran through the viewports this call replaces
    viewportCount_ = count;
    if (count) std::memcpy(viewports_, viewports, count * sizeof(D3D11_VIEWPORT));
    viewportsKnown_ = true;
    movedMask_ = 0;
    movedBy_ = 0;
    redirect_.viewportsScaled = false;
    // Into the redirect's target: the game's viewports at its size.
    if (redirect_.substituted)
    {
        ScaleRasterizer();
        return true;
    }
    const uint64_t offset = gJitter.load(std::memory_order_acquire);
    if (offset && SceneBound()) return MoveViewports(offset);
    // Off: this is the last call the viewport hooks had to see.
    if (!offset) SettleViewports();
    return false;
}

// RSGetViewports answered with what the context holds: the entries it holds moved go back as the game set them.
// `room`: how many the caller's array takes.
void State::ViewportsRead(UINT room, D3D11_VIEWPORT* viewports) const noexcept
{
    for (uint32_t index = 0; index < viewportCount_ && index < room; ++index)
        if ((movedMask_ & (1u << index)) || redirect_.viewportsScaled) viewports[index] = viewports_[index];
}

// ---- OpenRedirect: the interface at the target's size ----
bool State::LastColourTarget(ColourTarget& out) noexcept
{
    out = ColourTarget{};
    FlushDraws();   // draws since the last bind went to what is bound now
    if (!drawnColour_) return false;
    D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
    drawnColour_->GetDesc(&viewDesc);
    if (viewDesc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || viewDesc.Texture2D.MipSlice != 0) return false;
    ComPtr<ID3D11Resource> resource;
    drawnColour_->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource.As(&texture)) || !texture) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1) return false;
    out.width = desc.Width;
    out.height = desc.Height;
    out.format = desc.Format;
    out.viewFormat = viewDesc.Format;
    out.texture = texture.Detach();
    return true;
}

// The typeless group of a format the window works with (UNKNOWN: none it works with).
DXGI_FORMAT TypelessOf(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool State::EnsureInterfaceTexture() noexcept
{
    Redirect& r = redirect_;
    if (ui_ && uiWidth_ == r.targetWidth && uiHeight_ == r.targetHeight && uiFormat_ == r.family) return true;
    ui_.Reset();
    uiWidth_ = uiHeight_ = 0;
    uiFormat_ = DXGI_FORMAT_UNKNOWN;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = r.targetWidth;
    desc.Height = r.targetHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = r.family;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &ui_)) || !ui_)
    {
        ui_.Reset();
        return false;
    }
    uiWidth_ = r.targetWidth;
    uiHeight_ = r.targetHeight;
    uiFormat_ = r.family;
    return true;
}

bool State::OpenRedirect(ID3D11Texture2D* camera, ID3D11Texture2D* upscaled, ID3D11Texture2D* target) noexcept
{
    CloseRedirect();
    if (!camera || !upscaled || !target || camera == target || swapping_) return false;
    D3D11_TEXTURE2D_DESC from{}, to{}, image{};
    camera->GetDesc(&from);
    target->GetDesc(&to);
    upscaled->GetDesc(&image);
    if (!from.Width || !from.Height || from.Width > to.Width || from.Height > to.Height || to.SampleDesc.Count != 1
        || image.Width != to.Width || image.Height != to.Height)
        return false;
    Redirect& r = redirect_;
    r.camera = camera;
    r.upscaled = upscaled;
    r.target = target;
    r.sourceWidth = from.Width;
    r.sourceHeight = from.Height;
    r.targetWidth = to.Width;
    r.targetHeight = to.Height;
    r.scaleX = float(to.Width) / float(from.Width);
    r.scaleY = float(to.Height) / float(from.Height);
    r.family = TypelessOf(to.Format);
    r.open = true;
    redirectFrame_ = RedirectShown{};
    redirectFrame_.windows = 1;
    redirectFrame_.sourceWidth = from.Width;
    redirectFrame_.sourceHeight = from.Height;
    redirectFrame_.targetWidth = to.Width;
    redirectFrame_.targetHeight = to.Height;
    gSkippedDraws.store(0, std::memory_order_relaxed);
    const ULONGLONG now = GetTickCount64();
    traceOn_ = now - traceMs_ >= 10000;
    if (traceOn_)
    {
        traceMs_ = now;
        traceCount_ = traceDropped_ = traceDrawsBefore_ = traceReadsBefore_ = 0;
    }
    gWindowDraws.store(0, std::memory_order_relaxed);
    gRedirectLive.store(true, std::memory_order_seq_cst);
    // What the context holds now: the camera's image may still be bound for reading (the game skips a bind it thinks
    // is there), and so may a target.
    ID3D11ShaderResourceView* reads[32]{};
    immediate_->PSGetShaderResources(0, 32, reads);
    ID3D11ShaderResourceView* passReads[32]{};
    if (RedirectReads(0, 32, reads, passReads)) immediate_->PSSetShaderResources(0, 32, passReads);
    for (ID3D11ShaderResourceView* view : reads)
        if (view) view->Release();
    if (!r.open) return true;   // closed again on the way
    ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* depth = nullptr;
    immediate_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, views, &depth);
    ID3D11RenderTargetView* pass[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* passDepth = nullptr;
    if (RedirectBind(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, views, depth, pass, passDepth))
        immediate_->OMSetRenderTargets(1, pass, passDepth);
    for (ID3D11RenderTargetView* view : views)
        if (view) view->Release();
    if (depth) depth->Release();
    return true;
}

// The window ends early: whatever the game draws from here goes where it would without the mod, and nothing of ours
// is copied over the target.
void State::FailRedirect(const char* why) noexcept
{
    if (!redirect_.open) return;
    redirectFrame_.failed = 1;
    redirectFrame_.why = why;
    CloseRedirect();
}

void State::CloseRedirect() noexcept
{
    Redirect& r = redirect_;
    if (!r.open) return;
    if (r.substituted && !swapping_)
    {
        // The game's own targets back on the context, then its own viewports and scissors.
        ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        for (UINT slot = 0; slot < r.gameCount && slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) views[slot] = r.gameViews[slot].Get();
        immediate_->OMSetRenderTargets(r.gameCount, r.gameCount ? views : nullptr, r.gameDepth.Get());
    }
    UnscaleRasterizer();
    r.substituted = false;
    // The game's own stretch of its screen went to the back buffer, and read the interface texture in its place. What
    // it read is the screen texture from the next window on. Nothing of ours is copied over the frame the game made:
    // an interface texture that took an effect's scratch draws for the screen's covered it (Jalopy, 22 Dec).
    SettleStretch();
    const Redirect::Sized* const shown = r.stretched ? &r.sized[r.stretched - 1] : nullptr;
    redirectFrame_.stretched = !redirectFrame_.failed && !r.lost && r.source && shown && shown->texture == r.source.Get() ? 1 : 0;
    if ((redirectFrame_.failed && r.binds) || r.lost) screen_.Lost();
    else if (!redirectFrame_.failed && (r.sourceWidth < r.targetWidth || r.sourceHeight < r.targetHeight))
        screen_.Shown(shown ? shown->serial : 0, shown ? shown->bind : 0);
    // The game's own views of the camera's image and of its screen back in the slots ours still hold.
    if (r.swappedReads && !swapping_)
    {
        ID3D11ShaderResourceView* held[32]{};
        immediate_->PSGetShaderResources(0, 32, held);
        for (UINT slot = 0; slot < 32; ++slot)
        {
            if (!(r.swappedReads & (1u << slot))) continue;
            bool ours = false;
            for (const ComPtr<ID3D11ShaderResourceView>& made : r.reads) ours = ours || (made && made.Get() == held[slot]);
            for (const ComPtr<ID3D11ShaderResourceView>& made : r.screenReads) ours = ours || (made && made.Get() == held[slot]);
            if (ours)
            {
                ID3D11ShaderResourceView* const game = r.gameReads[slot].Get();
                immediate_->PSSetShaderResources(slot, 1, &game);
            }
        }
        for (ID3D11ShaderResourceView* view : held)
            if (view) view->Release();
    }
    gSkipDraws.store(false, std::memory_order_seq_cst);
    gRedirectLive.store(false, std::memory_order_seq_cst);
    redirectFrame_.binds = r.binds;
    redirectFrame_.depths = r.depths;
    redirectFrame_.clears = r.clears;
    redirectFrame_.discards = r.discards;
    redirectFrame_.substitutions = r.substitutions;
    redirectFrame_.cameraBinds = r.cameraBinds;
    redirectFrame_.draws = gSkippedDraws.exchange(0, std::memory_order_relaxed);
    TraceFlush();
    r = Redirect{};
    // The viewport hooks go back to what SetJitter alone needs.
    if (!gJitter.load(std::memory_order_acquire)) SettleViewports();
}

// A view of ours on the interface texture in the format of the game's view of its screen texture.
ID3D11RenderTargetView* State::RedirectView(ID3D11RenderTargetView* game) noexcept
{
    Redirect& r = redirect_;
    D3D11_RENDER_TARGET_VIEW_DESC desc{};
    game->GetDesc(&desc);
    if (TypelessOf(desc.Format) != r.family || !EnsureInterfaceTexture()) return nullptr;
    for (const ComPtr<ID3D11RenderTargetView>& view : r.views)
    {
        if (!view) continue;
        D3D11_RENDER_TARGET_VIEW_DESC have{};
        view->GetDesc(&have);
        if (have.Format == desc.Format) return view.Get();
    }
    for (ComPtr<ID3D11RenderTargetView>& view : r.views)
    {
        if (view) continue;
        D3D11_RENDER_TARGET_VIEW_DESC made{};
        made.Format = desc.Format;
        made.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateRenderTargetView(ui_.Get(), &made, &view)) || !view)
        {
            view.Reset();
            return nullptr;
        }
        return view.Get();
    }
    return nullptr;
}

// A view of ours on `texture` (DLSS's image, or the interface texture), one of `views`, in the format of the game's view
// of the texture it stands in for (null: none can be made).
ID3D11ShaderResourceView* State::StandInRead(ID3D11Texture2D* texture, ComPtr<ID3D11ShaderResourceView> (&views)[4],
    ID3D11ShaderResourceView* game) noexcept
{
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    game->GetDesc(&desc);
    if (!texture || desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return nullptr;
    for (const ComPtr<ID3D11ShaderResourceView>& view : views)
    {
        if (!view) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC have{};
        view->GetDesc(&have);
        if (have.Format == desc.Format) return view.Get();
    }
    for (ComPtr<ID3D11ShaderResourceView>& view : views)
    {
        if (view) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC made{};
        made.Format = desc.Format;
        made.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        made.Texture2D.MostDetailedMip = 0;
        made.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(texture, &made, &view)) || !view)
        {
            view.Reset();
            return nullptr;
        }
        return view.Get();
    }
    return nullptr;
}

uint64_t EffectSerial(ID3D11DeviceChild* resource, bool create) noexcept;   // below

// 1 + where `texture` is among the textures of the screen's size this window bound (0: not one). `bound`: the game binds it
// now, so it is noted if it is new, and the runtime takes it out of every slot it was read through.
uint32_t State::SizedTexture(ID3D11Resource* texture, bool bound) noexcept
{
    Redirect& r = redirect_;
    uint32_t at = 0;
    for (uint32_t index = 0; index < r.sizedCount && !at; ++index)
        if (r.sized[index].texture == texture) at = index + 1;
    if (!bound) return at;
    if (!at && r.sizedCount < std::size(r.sized))
    {
        r.sized[r.sizedCount] = {texture, EffectSerial(texture, true), r.sizedBinds};
        at = ++r.sizedCount;
    }
    ++r.sizedBinds;
    for (uint8_t& slot : r.readSlots)
        if (at && slot == at) slot = 0;
    return at;
}

// The draws since the last look, where they went to the back buffer: the first of them is the game's stretch of its
// screen, and the texture of the screen's size its pixel shader read is the screen (the lowest slot's, where stale
// views of others sit in the higher ones).
void State::SettleStretch() noexcept
{
    Redirect& r = redirect_;
    const uint32_t draws = gWindowDraws.load(std::memory_order_relaxed);
    if (r.onTarget && !r.stretched && draws != r.drawsFrom)
        for (const uint8_t slot : r.readSlots)
            if (slot)
            {
                r.stretched = slot;
                break;
            }
    r.drawsFrom = draws;
}

// The context's state was cleared or replaced: nothing the window noted is bound any more.
void State::ForgetWindowReads() noexcept
{
    SettleStretch();
    std::fill(std::begin(redirect_.readSlots), std::end(redirect_.readSlots), uint8_t{0});
    redirect_.onTarget = false;
}

// The game's PSSetShaderResources while the window is open. True: `pass` goes on instead, with every view of the
// camera's image replaced by ours of DLSS's image (the game's copy of its camera's image to its screen then copies
// DLSS's, the right way up and in the game's own conversion), and every view of the screen texture whose draws went to
// the interface texture by ours of that (the game's stretch over the back buffer then copies it texel for texel).
bool State::RedirectReads(UINT start, UINT count, ID3D11ShaderResourceView* const* views, ID3D11ShaderResourceView** pass) noexcept
{
    Redirect& r = redirect_;
    if (!r.open || !views || start >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) return false;
    count = (std::min)(count, UINT(D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) - start);
    if (r.onTarget) SettleStretch();   // the draws so far read what the slots held until now
    bool swapped = false;
    for (UINT index = 0; index < count; ++index)
    {
        ID3D11ShaderResourceView* const view = views[index];
        pass[index] = view;
        const UINT slot = start + index;
        const uint32_t bit = slot < 32 ? 1u << slot : 0u;
        bool mine = false, mineScreen = false;
        for (const ComPtr<ID3D11ShaderResourceView>& made : r.reads) mine = mine || (made && made.Get() == view);
        for (const ComPtr<ID3D11ShaderResourceView>& made : r.screenReads) mineScreen = mineScreen || (made && made.Get() == view);
        if (slot < std::size(r.readSlots))
            r.readSlots[slot] = mineScreen ? uint8_t(SizedTexture(r.source.Get(), false)) : uint8_t{0};
        if (!view || mine || mineScreen)
        {
            if (!mine && !mineScreen) r.swappedReads &= ~bit;
            continue;
        }
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        const bool camera = resource.Get() == r.camera.Get(), screen = r.source && resource.Get() == r.source.Get();
        if (!camera && slot < std::size(r.readSlots)) r.readSlots[slot] = uint8_t(SizedTexture(resource.Get(), false));
        if (!camera && !screen)
        {
            r.swappedReads &= ~bit;
            continue;
        }
        ID3D11ShaderResourceView* const ours = camera ? StandInRead(r.upscaled.Get(), r.reads, view)
            : StandInRead(ui_.Get(), r.screenReads, view);
        if (!ours)
        {
            if (screen) r.lost = true;   // what the game drew there is in the interface texture alone
            continue;
        }
        pass[index] = ours;
        swapped = true;
        if (camera) ++r.substitutions;
        if (camera && traceOn_)
        {
            if (traceCount_) ++trace_[traceCount_ - 1].reads;
            else ++traceReadsBefore_;
        }
        if (bit)
        {
            r.swappedReads |= bit;
            r.gameReads[slot] = view;
        }
    }
    return swapped;
}

// Ours at the target's size for a depth-stencil view of the game's at the source's (cleared to 1.0 and 0 when made
// for this window); the game's own when it already has the target's size; null when neither fits.
ID3D11DepthStencilView* State::RedirectDepthView(ID3D11DepthStencilView* game) noexcept
{
    Redirect& r = redirect_;
    for (size_t index = 0; index < std::size(r.gameDepths); ++index)
        if (r.gameDepths[index].Get() == game) return r.ourDepths[index].Get();
    D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
    game->GetDesc(&viewDesc);
    ComPtr<ID3D11Resource> resource;
    game->GetResource(&resource);
    // Another view of a texture that has its stand-in already (a read-only view, a view the game made again).
    for (size_t index = 0; index < std::size(r.gameDepthTextures); ++index)
        if (resource && r.gameDepthTextures[index].Get() == resource.Get() && r.ourDepths[index]) return r.ourDepths[index].Get();
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource.As(&texture)) || !texture) return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (viewDesc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || viewDesc.Texture2D.MipSlice != 0 || desc.SampleDesc.Count != 1)
        return nullptr;
    if (desc.Width == r.targetWidth && desc.Height == r.targetHeight) return game;
    if (desc.Width != r.sourceWidth || desc.Height != r.sourceHeight) return nullptr;
    size_t slot = std::size(r.gameDepths);
    for (size_t index = 0; index < std::size(r.gameDepths); ++index)
        if (!r.gameDepths[index])
        {
            slot = index;
            break;
        }
    if (slot == std::size(r.gameDepths)) return nullptr;
    // The texture: one kept from an earlier frame at this size and format, else a new one.
    RedirectDepth* kept = nullptr;
    for (RedirectDepth& entry : redirectDepth_)
        if (entry.texture && entry.format == desc.Format && entry.width == r.targetWidth && entry.height == r.targetHeight) kept = &entry;
    if (!kept)
    {
        RedirectDepth* empty = &redirectDepth_[0];
        for (RedirectDepth& entry : redirectDepth_)
            if (!entry.texture)
            {
                empty = &entry;
                break;
            }
        D3D11_TEXTURE2D_DESC made{};
        made.Width = r.targetWidth;
        made.Height = r.targetHeight;
        made.MipLevels = 1;
        made.ArraySize = 1;
        made.Format = desc.Format;
        made.SampleDesc.Count = 1;
        made.Usage = D3D11_USAGE_DEFAULT;
        made.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> fresh;
        if (FAILED(device_->CreateTexture2D(&made, nullptr, &fresh)) || !fresh) return nullptr;
        empty->texture = fresh;
        empty->format = desc.Format;
        empty->width = r.targetWidth;
        empty->height = r.targetHeight;
        kept = empty;
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC ourDesc{};
    ourDesc.Format = viewDesc.Format;
    ourDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ourDesc.Flags = 0;
    ComPtr<ID3D11DepthStencilView> ours;
    if (FAILED(device_->CreateDepthStencilView(kept->texture.Get(), &ourDesc, &ours)) || !ours) return nullptr;
    // What the game's interface finds in its own depth-stencil after the scene is not carried over. It starts as the
    // game's last clear of that texture in this window left it, else at the far plane (0 where the scene's depth is
    // reversed, as Subnautica's is: an interface drawn with a depth test against 1.0 there would fail everywhere) and
    // with no stencil marks.
    const bool reversed = kept_.direction.known && kept_.direction.reversed;
    if (r.clearedTexture && r.clearedTexture.Get() == resource.Get())
        immediate_->ClearDepthStencilView(ours.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
            (r.clearedFlags & D3D11_CLEAR_DEPTH) ? r.clearedDepth : (reversed ? 0.0f : 1.0f),
            (r.clearedFlags & D3D11_CLEAR_STENCIL) ? r.clearedStencil : 0);
    else immediate_->ClearDepthStencilView(ours.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, reversed ? 0.0f : 1.0f, 0);
    r.gameDepths[slot] = game;
    r.ourDepths[slot] = ours;
    r.gameDepthTextures[slot] = resource;
    ++r.depths;
    return ours.Get();
}

// The game's bind while the window is open, as it is about to go on. True: `passViews` and `passDepth` go on instead
// (slot 0 ours, the rest null).
bool State::RedirectBind(UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth,
    ID3D11RenderTargetView** passViews, ID3D11DepthStencilView*& passDepth) noexcept
{
    Redirect& r = redirect_;
    SettleStretch();
    r.onTarget = false;
    // Remembered as the game asked for it, to be put back when the window closes.
    r.gameCount = (std::min)(count, UINT(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT));
    for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot)
        r.gameViews[slot] = views && slot < r.gameCount ? views[slot] : nullptr;
    r.gameDepth = depth;

    // Slot 0 decides; a bind with more colour targets than one is neither the camera's image alone nor the screen's.
    ID3D11RenderTargetView* const first = views && r.gameCount ? views[0] : nullptr;
    bool more = false;
    for (UINT slot = 1; views && slot < r.gameCount; ++slot) more = more || views[slot] != nullptr;
    // Ours already (the game handed back a view it read from the context).
    bool mineScreen = false, mineCamera = false;
    for (const ComPtr<ID3D11RenderTargetView>& made : r.views) mineScreen = mineScreen || (made && made.Get() == first);
    for (const ComPtr<ID3D11RenderTargetView>& made : r.cameraViews) mineCamera = mineCamera || (made && made.Get() == first);
    bool onSource = false, onCamera = false;
    char tag = first ? 'o' : '-';
    D3D11_TEXTURE2D_DESC seen{};
    DXGI_FORMAT seenFormat = DXGI_FORMAT_UNKNOWN;
    if (first && !mineScreen && !mineCamera)
    {
        ComPtr<ID3D11Resource> resource;
        first->GetResource(&resource);
        D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
        first->GetDesc(&viewDesc);
        seenFormat = viewDesc.Format;
        ComPtr<ID3D11Texture2D> texture;
        if (resource && SUCCEEDED(resource.As(&texture)) && texture) texture->GetDesc(&seen);
        const bool whole = viewDesc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && viewDesc.Texture2D.MipSlice == 0;
        if (resource && resource.Get() == r.camera.Get())
        {
            // What the game draws into its camera's image after the scene (Subnautica: its interface camera) goes onto
            // DLSS's image, which the game reads in the camera image's place.
            onCamera = whole;
            tag = 'C';
        }
        else if (resource && resource.Get() == r.target.Get())
        {
            r.onTarget = true;
            tag = 'B';
        }
        else
        {
            // Of the textures of the camera's size and the back buffer's family, the game's screen texture is the one
            // its stretch over the back buffer read in the windows before (screenrole.1). The others are its effects'.
            const uint32_t sized = texture && whole && (r.sourceWidth < r.targetWidth || r.sourceHeight < r.targetHeight)
                && TypelessOf(viewDesc.Format) == r.family && seen.Width == r.sourceWidth && seen.Height == r.sourceHeight
                && seen.SampleDesc.Count == 1 ? SizedTexture(resource.Get(), true) : 0;
            if (resource && r.source && resource.Get() == r.source.Get())
            {
                onSource = whole;
                tag = 'S';
            }
            else if (sized && !r.source && screen_.Is(r.sized[sized - 1].serial, r.sized[sized - 1].bind))
            {
                r.source = texture;
                onSource = true;
                tag = 'S';
                if (screenSaid_ != r.sized[sized - 1].bind + 1 && screenLines_ < kCameraReports)
                {
                    screenSaid_ = r.sized[sized - 1].bind + 1;
                    ++screenLines_;
                    LogLine(L"scene window: the game's screen texture is the one its stretch over the back buffer reads, bound "
                        L"after %u other binds of textures of its size; what it draws there goes on at the back buffer's size",
                        r.sized[sized - 1].bind);
                }
            }
        }
    }
    else if (mineScreen)
    {
        SizedTexture(r.source.Get(), true);
        tag = 's';
    }
    else if (mineCamera) tag = 'c';

    const bool ours = mineScreen || mineCamera;
    const bool camera = onCamera || mineCamera;
    ID3D11RenderTargetView* swapped = nullptr;
    ID3D11DepthStencilView* swappedDepth = nullptr;
    bool fits = (onSource || onCamera || ours) && !more;
    if (fits) swapped = ours ? first : onCamera ? CameraView(first) : RedirectView(first);
    if (fits && depth) swappedDepth = RedirectDepthView(depth);
    fits = fits && swapped && (!depth || swappedDepth);
    TraceBind(tag, seen.Width, seen.Height, seenFormat, fits);
    r.drawsFrom = gWindowDraws.load(std::memory_order_relaxed);   // a trace starts the count again
    if ((onSource || onCamera || ours) && !fits)
    {
        // What the game draws next would go where nothing of it is seen any more: the window closes here, and the
        // frame ends as the game draws it.
        FailRedirect(more ? "bound_with_more_targets" : !swapped ? (camera ? "no_camera_view" : "no_interface_view")
            : "no_depth_stand_in");
        return false;
    }
    if (fits)
    {
        for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) passViews[slot] = nullptr;
        passViews[0] = swapped;
        passDepth = swappedDepth;
        r.substituted = true;
        if (camera) ++r.cameraBinds;
        else ++r.binds;
        ScaleRasterizer();
        return true;
    }
    // Neither: what the game binds goes on as it is, through its own viewports and scissors.
    if (r.substituted) UnscaleRasterizer();
    r.substituted = false;
    return false;
}

// A view of ours on DLSS's image in the format of the game's view of its camera's image.
ID3D11RenderTargetView* State::CameraView(ID3D11RenderTargetView* game) noexcept
{
    Redirect& r = redirect_;
    D3D11_RENDER_TARGET_VIEW_DESC desc{};
    game->GetDesc(&desc);
    for (const ComPtr<ID3D11RenderTargetView>& view : r.cameraViews)
    {
        if (!view) continue;
        D3D11_RENDER_TARGET_VIEW_DESC have{};
        view->GetDesc(&have);
        if (have.Format == desc.Format) return view.Get();
    }
    for (ComPtr<ID3D11RenderTargetView>& view : r.cameraViews)
    {
        if (view) continue;
        D3D11_RENDER_TARGET_VIEW_DESC made{};
        made.Format = desc.Format;
        made.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateRenderTargetView(r.upscaled.Get(), &made, &view)) || !view)
        {
            view.Reset();
            return nullptr;
        }
        return view.Get();
    }
    return nullptr;
}

void State::TraceBind(char tag, uint32_t width, uint32_t height, DXGI_FORMAT format, bool redirected) noexcept
{
    if (!traceOn_) return;
    const uint32_t draws = gWindowDraws.exchange(0, std::memory_order_relaxed);
    if (traceCount_) trace_[traceCount_ - 1].draws += draws;
    else traceDrawsBefore_ += draws;
    if (traceCount_ >= std::size(trace_))
    {
        ++traceDropped_;
        return;
    }
    TraceEntry& entry = trace_[traceCount_++];
    entry = TraceEntry{};
    entry.tag = tag;
    entry.width = width;
    entry.height = height;
    entry.format = format;
    entry.redirected = redirected;
}

// The traced window into the log: one line of what it was, then the binds eight to a line.
void State::TraceFlush() noexcept
{
    if (!traceOn_) return;
    traceOn_ = false;
    const Redirect& r = redirect_;
    const uint32_t draws = gWindowDraws.exchange(0, std::memory_order_relaxed);
    if (traceCount_) trace_[traceCount_ - 1].draws += draws;
    else traceDrawsBefore_ += draws;
    LogLine(L"scene window trace: camera %ux%u -> target %ux%u; before the first bind %u draws, %u camera reads to DLSS's; %u "
        L"binds (%u more not traced); C camera image, S screen texture, B back buffer, c/s ours again, o other; "
        L"[tag size format draws reads >redirected]", r.sourceWidth, r.sourceHeight, r.targetWidth, r.targetHeight,
        traceDrawsBefore_, traceReadsBefore_, traceCount_, traceDropped_);
    for (uint32_t first = 0; first < traceCount_; first += 8)
    {
        wchar_t line[480]{};
        size_t used = 0;
        for (uint32_t index = first; index < traceCount_ && index < first + 8; ++index)
        {
            const TraceEntry& entry = trace_[index];
            const int wrote = _snwprintf_s(line + used, std::size(line) - used, _TRUNCATE, L"[%c %ux%u f%u d%u r%u%ls] ",
                wchar_t(entry.tag), entry.width, entry.height, unsigned(entry.format), entry.draws, entry.reads,
                !entry.redirected ? L"" : entry.tag == 'C' || entry.tag == 'c' ? L" >DLSS" : L" >UI");
            if (wrote <= 0) break;
            used += size_t(wrote);
        }
        LogLine(L"scene window passes %u-%u: %ls", first + 1, (std::min)(traceCount_, first + 8), line);
    }
}

// The game's viewports and scissors on the context at the target's size.
void State::ScaleRasterizer() noexcept
{
    Redirect& r = redirect_;
    if (swapping_) return;
    if (!viewportsKnown_) ReadViewports();
    D3D11_VIEWPORT scaled[kMaxViewports]{};
    for (uint32_t index = 0; index < viewportCount_; ++index)
    {
        scaled[index] = viewports_[index];
        scaled[index].TopLeftX *= r.scaleX;
        scaled[index].TopLeftY *= r.scaleY;
        scaled[index].Width *= r.scaleX;
        scaled[index].Height *= r.scaleY;
    }
    immediate_->RSSetViewports(viewportCount_, scaled);
    movedMask_ = 0;
    movedBy_ = 0;
    r.viewportsScaled = true;
    if (!r.scissorsKnown)
    {
        // How many are set, then those.
        UINT count = 0;
        immediate_->RSGetScissorRects(&count, nullptr);
        count = (std::min)(count, UINT(kMaxViewports));
        if (count) immediate_->RSGetScissorRects(&count, r.scissors);
        r.scissorCount = (std::min)(uint32_t(count), kMaxViewports);
        r.scissorsKnown = true;
    }
    D3D11_RECT rects[kMaxViewports]{};
    for (uint32_t index = 0; index < r.scissorCount; ++index)
    {
        rects[index].left = LONG(std::lround(double(r.scissors[index].left) * r.scaleX));
        rects[index].top = LONG(std::lround(double(r.scissors[index].top) * r.scaleY));
        rects[index].right = LONG(std::lround(double(r.scissors[index].right) * r.scaleX));
        rects[index].bottom = LONG(std::lround(double(r.scissors[index].bottom) * r.scaleY));
    }
    immediate_->RSSetScissorRects(r.scissorCount, rects);
    r.scissorsScaled = true;
}

// The game's own viewports and scissors back on the context.
void State::UnscaleRasterizer() noexcept
{
    Redirect& r = redirect_;
    if (swapping_) return;
    if (r.viewportsScaled && viewportsKnown_) immediate_->RSSetViewports(viewportCount_, viewports_);
    r.viewportsScaled = false;
    if (r.scissorsScaled && r.scissorsKnown) immediate_->RSSetScissorRects(r.scissorCount, r.scissors);
    r.scissorsScaled = false;
}

// The game's RSSetScissorRects while the window is open. True: it went on from here, scaled.
bool State::ScissorsSet(UINT count, const D3D11_RECT* rects) noexcept
{
    Redirect& r = redirect_;
    if (!r.open || swapping_) return false;
    if (count > kMaxViewports || (count && !rects))
    {
        r.scissorsKnown = false;
        r.scissorsScaled = false;
        return false;
    }
    r.scissorCount = count;
    if (count) std::memcpy(r.scissors, rects, count * sizeof(D3D11_RECT));
    r.scissorsKnown = true;
    r.scissorsScaled = false;
    if (!r.substituted) return false;
    FlushDraws();
    ScaleRasterizer();
    return true;
}

// A colour clear while the window is open. True: it went to the interface texture instead (a clear of the game's
// screen texture, whose content is drawn there now).
bool State::RedirectCleared(ID3D11RenderTargetView* view, const FLOAT* colour) noexcept
{
    Redirect& r = redirect_;
    if (!r.open || !view || !colour || swapping_) return false;
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ID3D11RenderTargetView* ours = nullptr;
    if (resource && resource.Get() == r.camera.Get()) ours = CameraView(view);
    else if (resource && r.source && resource.Get() == r.source.Get()) ours = RedirectView(view);
    if (!ours) return false;
    immediate_->ClearRenderTargetView(ours, colour);
    ++r.clears;
    return true;
}

// A depth-stencil clear while the window is open: a clear of a texture that has a stand-in of ours, through any view
// of it, is repeated on ours; one of a texture with none yet is remembered for the stand-in it may get.
void State::RedirectDepthCleared(ID3D11DepthStencilView* view, UINT flags, float depth, UINT8 stencil) noexcept
{
    Redirect& r = redirect_;
    if (!r.open || !view || swapping_) return;
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    bool mirrored = false;
    for (size_t index = 0; index < std::size(r.gameDepths); ++index)
        if (r.ourDepths[index] && (r.gameDepths[index].Get() == view || (resource && r.gameDepthTextures[index].Get() == resource.Get())))
        {
            immediate_->ClearDepthStencilView(r.ourDepths[index].Get(), flags, depth, stencil);
            mirrored = true;
        }
    if (mirrored || !resource) return;
    if (r.clearedTexture.Get() != resource.Get()) r.clearedFlags = 0;
    r.clearedTexture = resource;
    r.clearedFlags |= flags;
    if (flags & D3D11_CLEAR_DEPTH) r.clearedDepth = depth;
    if (flags & D3D11_CLEAR_STENCIL) r.clearedStencil = stencil;
}

// A discard while the window is open. True: left out (of the game's screen texture, whose content is drawn into the
// interface texture now and is not the game's to throw away there).
bool State::RedirectDiscarded(ID3D11Resource* resource) noexcept
{
    Redirect& r = redirect_;
    if (!r.open || !resource || !r.source || resource != r.source.Get()) return false;
    ++r.discards;
    return true;
}

// Before the clear runs: it ends the segment whose depth the feed wants, and names the direction of the next one.
void State::DepthCleared(ID3D11DepthStencilView* view, float value) noexcept
{
    FlushDraws();
    bool writes = false;
    const int found = DepthOf(view, writes);
    if (found < 0) return;
    EndDepthSegment(found, "clear", false);
    tracking_.depth[found].direction.Cleared(value);
}

// Before the discard runs: the content of every tracked target on that resource is about to go.
void State::Discarded(ID3D11Resource* resource) noexcept
{
    if (!resource) return;
    Tracking& t = tracking_;
    FlushDraws();
    for (int index = 0; index < kMaxTargets; ++index)
        if (t.depth[index].texture.Get() == resource) EndDepthSegment(index, "discard", false);
    for (int index = 0; index < kMaxTargets; ++index)
        if (t.velocity[index].texture.Get() == resource) EndVelocitySegment(index, "discard", false);
}

void State::EndDepthSegment(int index, const char* why, bool last) noexcept
{
    Tracking& t = tracking_;
    Target& target = t.depth[index];
    const uint32_t draws = target.segmentDraws;
    const JitterUse jitter = target.jitter;
    target.segmentDraws = 0;
    target.jitter = JitterUse{};
    if (draws) ++target.segments;
    if (t.frameOpen && !depthBlock_ && index != t.mainDepth && probeDepth_ == target.key && target.direction.known
        && draws >= live_policy::kMinSceneDraws && !jitter.Mixed() && (!replaying_ || !(listDrawnDepth_ & (1u << index)))
        && (target.samples == 1 || (convertMs_ && target.samples <= 16)))
        CopyDepth(target, draws, jitter, "probe", secondary_);
    if (index != t.mainDepth || !t.frameOpen || !draws) return;
    // Nothing is copied that could not become the shared texture.
    if (target.samples > 1 && (!target.direction.known || !convertMs_ || target.samples > 16)) { Skip(kSkipMsaa); return; }
    if (depthBlock_) { Skip(depthBlock_); return; }
    t.depthSegment.Draw(draws);
    if (!t.depthSegment.EndSegment(last)) return;
    // A list being replayed drew this segment and ends it itself: before the list runs the target does not hold it yet,
    // and after it the clear or discard has taken it. It still counts as the frame's best, so a lesser segment later in
    // the frame is not handed over in its place.
    if (replaying_ && (listDrawnDepth_ & (1u << index)))
    {
        if (recording_ && saved_ && target.subresource == 0) {
            recording_->Save(target, true, saved_, draws, jitter);
            return;
        }
        Skip(kSkipInList);
        ++diagnosis_.inList;
        return;
    }
    CopyDepth(target, draws, jitter, why, primary_);
}

void State::EndVelocitySegment(int index, const char* why, bool last) noexcept
{
    Tracking& t = tracking_;
    Target& target = t.velocity[index];
    const uint32_t draws = target.segmentDraws;
    target.segmentDraws = 0;
    if (draws) ++target.segments;
    if (t.frameOpen && draws && index != t.mainVelocity && probeVelocity_ == target.key
        && (!replaying_ || !(listDrawnVelocity_ & (1u << index)))) CopyVelocity(target,"probe",true);
    if (index != t.mainVelocity || !t.frameOpen || !draws) return;
    t.velocitySegment.Draw(draws);
    // A subsequent clear, discard or alias can destroy the vectors. Keep
    // the first eligible segment while it is still known to be readable.
    if (!t.velocitySegment.EndSegment(last || !t.velocitySegment.Captured())) return;
    if (replaying_ && (listDrawnVelocity_ & (1u << index))) {
        if (recording_) recording_->Save(target, false, saved_, draws, {});
        return;
    }
    CopyVelocity(target, why);
}

// One whole subresource of the game's into a texture of ours, on the game's context. A copy touches no pipeline
// state. The game's predicate, if one is set, is suspended for it and put back: a predicated copy may not happen.
void State::CopyWhole(ID3D11Resource* to, ID3D11Resource* from, uint32_t subresource, const D3D11_BOX* box) noexcept
{
    ID3D11DeviceContext* const context = immediate_.Get();
    ID3D11Predicate* predicate = nullptr;
    BOOL predicateValue = FALSE;
    context->GetPredication(&predicate, &predicateValue);
    if (predicate) context->SetPredication(nullptr, FALSE);
    context->CopySubresourceRegion(to, 0, 0, 0, 0, from, subresource, box);
    if (predicate)
    {
        context->SetPredication(predicate, predicateValue);
        predicate->Release();
    }
}

void State::CopyDepth(const Target& source, uint32_t draws, const JitterUse& jitter, const char* why, DepthChannel& channel) noexcept
{
    // V1.8: a frame whose depth the game handed XeSS keeps that one (OfferGameInput).
    if (gameFrame_ == frame_ && std::strcmp(why, "game_input") != 0) return;
    DepthCopy& copy = channel.copy;
    const DXGI_FORMAT family = live_policy::DepthCopyFormat(source.format);
    if (!copy.texture || copy.width != source.width || copy.height != source.height || copy.format != family
        || copy.samples != source.samples || copy.quality != source.quality)
    {
        copy = DepthCopy{};
        // The typeless family, so the copy is allowed, and no depth-stencil binding, so a shader may read it.
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = source.width;
        desc.Height = source.height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = family;
        desc.SampleDesc = { source.samples,source.quality };
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
        viewDesc.Format = live_policy::DepthReadFormat(source.format);
        viewDesc.ViewDimension = source.samples > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
        if (source.samples == 1) viewDesc.Texture2D.MipLevels = 1;
        if (family == DXGI_FORMAT_UNKNOWN || FAILED(device_->CreateTexture2D(&desc, nullptr, &copy.texture)) || !copy.texture
            || FAILED(device_->CreateShaderResourceView(copy.texture.Get(), &viewDesc, &copy.view)) || !copy.view)
        {
            copy = DepthCopy{};
            Skip(kSkipDepthCopy);
            return;
        }
        copy.width = source.width;
        copy.height = source.height;
        copy.format = family;
        copy.samples = source.samples;
        copy.quality = source.quality;
    }
    CopyWhole(copy.texture.Get(), source.texture.Get(), source.subresource);
    if (copy.key != source.key) copy.direction = live_policy::DepthDirection{};
    if (source.direction.known) copy.direction = source.direction;
    copy.key = source.key;
    copy.frame = frame_;
    copy.draws = draws;
    copy.jitter = jitter;
    if (&channel == &primary_) tracking_.depthWhy = why;
}

void State::CopyVelocity(const Target& source, const char* why, bool probe) noexcept
{
    // V1.8: a frame whose vectors the game handed XeSS keeps those (OfferGameInput).
    if (gameFrame_ == frame_ && std::strcmp(why, "game_input") != 0) return;
    Shared& shared = probe ? otherVelocity_ : sharedVelocity_;
    // Cut to the part of the target the scene was drawn in (alpha.29; from its top-left).
    const live_policy::SceneRegion region = FrameRegion(source.width, source.height);
    const bool narrow = source.format == DXGI_FORMAT_R32G32_FLOAT;
    if (narrow) {
        // Another target the feed only compares with has no such copy: it goes without.
        if (probe || !NarrowVelocity(source, region)) { Skip(kSkipVelocityShare); return; }
    }
    else if (!shared.texture || shared.width != region.width || shared.height != region.height || shared.format != source.format)
    {
        if (shared.failedWidth == region.width && shared.failedHeight == region.height && shared.failedFormat == source.format)
        {
            Skip(kSkipVelocityShare);
            return;
        }
        ComPtr<ID3D11Texture2D> texture;
        HANDLE handle = nullptr;
        if (!CreateShared(device_.Get(), region.width, region.height, source.format,
                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, texture, handle)
            && !CreateShared(device_.Get(), region.width, region.height, source.format, D3D11_BIND_SHADER_RESOURCE, texture, handle))
        {
            shared.failedWidth = region.width;
            shared.failedHeight = region.height;
            shared.failedFormat = source.format;
            Skip(kSkipVelocityShare);
            return;
        }
        Publish(shared, texture, handle, region.width, region.height, source.format);
    }
    const D3D11_BOX box{region.x, region.y, 0, region.x + region.width, region.y + region.height, 1};
    if (!narrow) CopyWhole(shared.texture.Get(), source.texture.Get(), source.subresource, region.part ? &box : nullptr);
    if (probe) {
        otherVelocityFrame_ = frame_;
        copiedVelocity_ = source.key;
        return;
    }
    velocityRegion_ = region;
    velocityFreshFrame_ = frame_;
    kept_.velocityKey = source.key;
    kept_.velocityFormat = narrow ? DXGI_FORMAT_R16G16_FLOAT : source.format;
    kept_.velocityDraws = source.frameDraws;
    tracking_.velocityWhy = why;
}

// A shared texture created again: a new generation for the bridge, and the old handle stays open until a
// CaptureFrame has reported the new one.
void State::Publish(Shared& shared, const ComPtr<ID3D11Texture2D>& texture, HANDLE handle, uint32_t width, uint32_t height,
    DXGI_FORMAT format) noexcept
{
    Retire(shared.handle);
    shared = Shared{};
    shared.texture = texture;
    shared.handle = handle;
    shared.generation = ++generations_;
    shared.width = width;
    shared.height = height;
    shared.format = format;
}

void State::Retire(HANDLE handle) noexcept
{
    if (!handle) return;
    for (Retired& slot : retired_)
        if (!slot.handle)
        {
            slot.handle = handle;
            slot.published = false;
            return;
        }
    // More recreations than slots before one Present: the oldest goes now.
    CloseHandle(retired_[0].handle);
    for (int index = 1; index < kMaxRetired; ++index) retired_[index - 1] = retired_[index];
    retired_[kMaxRetired - 1].handle = handle;
    retired_[kMaxRetired - 1].published = false;
}

void State::CloseRetired(bool all) noexcept
{
    for (Retired& slot : retired_)
        if (slot.handle && (all || slot.published))
        {
            CloseHandle(slot.handle);
            slot = Retired{};
        }
}

bool State::EnsureSharedDepth(DepthChannel& channel, uint32_t width, uint32_t height) noexcept
{
    Shared& shared = channel.shared;
    if (shared.texture && shared.width == width && shared.height == height) return true;
    if (shared.failedWidth == width && shared.failedHeight == height) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
    viewDesc.Format = DXGI_FORMAT_R32_FLOAT;
    viewDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11Texture2D> texture, scratch;
    ComPtr<ID3D11UnorderedAccessView> target;
    HANDLE handle = nullptr;
    bool made = CreateShared(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
            D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, texture, handle)
        && SUCCEEDED(device_->CreateUnorderedAccessView(texture.Get(), &viewDesc, &target)) && target;
    if (!made)
    {
        // A device that shares no texture with unordered access: the pass writes a texture of ours and its result
        // is copied into the shared one.
        if (handle) CloseHandle(handle);
        target.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        made = (CreateShared(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, texture, handle)
                || CreateShared(device_.Get(), width, height, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, texture, handle))
            && SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &scratch)) && scratch
            && SUCCEEDED(device_->CreateUnorderedAccessView(scratch.Get(), &viewDesc, &target)) && target;
        if (!made)
        {
            if (handle) CloseHandle(handle);
            shared.failedWidth = width;
            shared.failedHeight = height;
            shared.failedFormat = DXGI_FORMAT_R32_FLOAT;
            return false;
        }
    }
    Publish(shared, texture, handle, width, height, DXGI_FORMAT_R32_FLOAT);
    channel.target = target;
    channel.scratch = scratch;
    return true;
}

// A device created single-threaded (Unity on Direct3D 11 does this unless told otherwise, The Forest) makes no deferred
// context: the pass runs on the immediate context itself, and what it binds there (the compute shader, shader
// resource and unordered access slot 0, the predicate) is put back as the game left it. Called with the observer's
// lock held, so the hooks do not see these calls.
bool State::ConvertDepthImmediate(DepthChannel& channel, ID3D11ShaderResourceView* source, ID3D11UnorderedAccessView* target, uint32_t width,
    uint32_t height) noexcept
{
    DispatchImmediate(channel.copy.samples > 1 ? convertMs_.Get() : convert_.Get(), depthParams_.Get(), source, target, width, height,
        channel.scratch.Get(), channel.shared.texture.Get());
    return true;
}

void State::DispatchImmediate(ID3D11ComputeShader* ours, ID3D11Buffer* params, ID3D11ShaderResourceView* source, ID3D11UnorderedAccessView* target,
    uint32_t width, uint32_t height, ID3D11Texture2D* scratch, ID3D11Texture2D* shared) noexcept
{
    ID3D11DeviceContext* const context = immediate_.Get();
    ID3D11ComputeShader* shader = nullptr;
    ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES]{};
    UINT instanceCount = D3D11_SHADER_MAX_INTERFACES;
    context->CSGetShader(&shader, instances, &instanceCount);
    if (instanceCount > D3D11_SHADER_MAX_INTERFACES) instanceCount = D3D11_SHADER_MAX_INTERFACES;
    ID3D11ShaderResourceView* gameSource = nullptr;
    context->CSGetShaderResources(0, 1, &gameSource);
    ID3D11UnorderedAccessView* gameTarget = nullptr;
    context->CSGetUnorderedAccessViews(0, 1, &gameTarget);
    ID3D11Predicate* predicate = nullptr;
    BOOL predicateValue = FALSE;
    context->GetPredication(&predicate, &predicateValue);
    if (predicate) context->SetPredication(nullptr, FALSE);

    ComPtr<ID3D11Buffer> previous;
    UINT start = 0, size = 0;
    if (immediate1_) immediate1_->CSGetConstantBuffers1(0,1,&previous,&start,&size);
    else context->CSGetConstantBuffers(0,1,&previous);
    context->CSSetConstantBuffers(0,1,&params);
    context->CSSetShader(ours, nullptr, 0);
    context->CSSetShaderResources(0, 1, &source);
    context->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
    context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

    // The game's own back where the pass bound, which also lets go of ours before the copy reads the result.
    if (immediate1_ && previous && size) immediate1_->CSSetConstantBuffers1(0,1,previous.GetAddressOf(),&start,&size);
    else context->CSSetConstantBuffers(0,1,previous.GetAddressOf());
    context->CSSetShader(shader, instanceCount ? instances : nullptr, instanceCount);
    context->CSSetShaderResources(0, 1, &gameSource);
    context->CSSetUnorderedAccessViews(0, 1, &gameTarget, nullptr);
    if (scratch) context->CopyResource(shared, scratch);
    if (predicate) context->SetPredication(predicate, predicateValue);

    if (shader) shader->Release();
    for (UINT i = 0; i < instanceCount; ++i)
        if (instances[i]) instances[i]->Release();
    if (gameSource) gameSource->Release();
    if (gameTarget) gameTarget->Release();
    if (predicate) predicate->Release();
}

// The game's vectors through a copy of ours (theirs may still be bound as a target) into the shared texture.
bool State::NarrowVelocity(const Target& source, const live_policy::SceneRegion& region) noexcept
{
    if (narrowFailed_) return false;
    const auto fail = [&](const char* step) {
        narrowFailed_ = true;
        LogLine(L"vectors of two 32-bit floats cannot be handed over: %hs", step);
        return false;
    };
    if (!narrow_ && (FAILED(device_->CreateComputeShader(dxbc::VectorsCS.pShaderBytecode, dxbc::VectorsCS.BytecodeLength, nullptr, &narrow_)) || !narrow_))
        return fail("shader");
    Shared& shared = sharedVelocity_;
    if (!shared.texture || !wide_ || !narrowWrite_ || shared.width != region.width || shared.height != region.height || shared.format != DXGI_FORMAT_R16G16_FLOAT)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = region.width;
        desc.Height = region.height;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32G32_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        wide_.Reset(); wideRead_.Reset(); narrowWrite_.Reset();
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &wide_)) || FAILED(device_->CreateShaderResourceView(wide_.Get(), nullptr, &wideRead_)))
            return fail("copy");
        ComPtr<ID3D11Texture2D> texture;
        HANDLE handle = nullptr;
        if (!CreateShared(device_.Get(), region.width, region.height, DXGI_FORMAT_R16G16_FLOAT,
                D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, texture, handle)) return fail("shared_texture");
        if (FAILED(device_->CreateUnorderedAccessView(texture.Get(), nullptr, &narrowWrite_))) {
            CloseHandle(handle);
            return fail("view");
        }
        Publish(shared, texture, handle, region.width, region.height, DXGI_FORMAT_R16G16_FLOAT);
        LogLine(L"vectors of two 32-bit floats: handed over as two 16-bit ones, %ux%u", region.width, region.height);
    }
    const D3D11_BOX box{region.x, region.y, 0, region.x + region.width, region.y + region.height, 1};
    CopyWhole(wide_.Get(), source.texture.Get(), source.subresource, region.part ? &box : nullptr);
    DispatchImmediate(narrow_.Get(), nullptr, wideRead_.Get(), narrowWrite_.Get(), region.width, region.height, nullptr, nullptr);
    return true;
}

// At Present: the depth copy's first channel into the shared R32_FLOAT texture. Recorded on our own deferred context
// and run with the context state restored, so the game's pipeline state is as it left it; on a single-threaded device
// on the immediate context with what it binds put back (ConvertDepthImmediate).
bool State::ConvertDepth(DepthChannel& channel) noexcept
{
    const DepthCopy& copy = channel.copy;
    if (depthBlock_ || !convert_ || (copy.samples > 1 && (!convertMs_ || !copy.direction.known)))
    {
        Skip(depthBlock_ ? depthBlock_ : kSkipDeferred);
        return false;
    }
    // Cut to the part of the target the scene was drawn in (alpha.29): it starts at the top-left, so the pass, which
    // fills its target from the copy's top-left, only needs a target of the part's size.
    const live_policy::SceneRegion region = FrameRegion(copy.width, copy.height);
    if (!EnsureSharedDepth(channel,region.width, region.height))
    {
        Skip(kSkipDepthShare);
        return false;
    }
    if (region.part && !regionLogged_)
    {
        regionLogged_ = true;
        LogLine(L"the scene is drawn in %ux%u of its %ux%u targets (Unreal's screen percentage): its depth and vectors are "
            L"cut to that part from now on", region.width, region.height, copy.width, copy.height);
    }
    const uint32_t values[] = {region.x,region.y,uint32_t(copy.direction.reversed),0};
    if (!depthParams_ || std::memcmp(values,depthValues_,sizeof(values))) {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = sizeof(values);
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA data{values,0,0};
        ComPtr<ID3D11Buffer> params;
        if (FAILED(device_->CreateBuffer(&desc,&data,&params)) || !params) { Skip(kSkipDepthCopy); return false; }
        depthParams_ = std::move(params);
        std::memcpy(depthValues_,values,sizeof(values));
    }
    if (&channel == &primary_) depthRegion_ = region;
    if (!recorder_) return ConvertDepthImmediate(channel,copy.view.Get(), channel.target.Get(), region.width, region.height);
    ID3D11DeviceContext* const recorder = recorder_.Get();
    ID3D11ShaderResourceView* const source = copy.view.Get();
    ID3D11UnorderedAccessView* const target = channel.target.Get();
    recorder->CSSetConstantBuffers(0,1,depthParams_.GetAddressOf());
    recorder->CSSetShader(copy.samples > 1 ? convertMs_.Get() : convert_.Get(), nullptr, 0);
    recorder->CSSetShaderResources(0, 1, &source);
    recorder->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
    recorder->Dispatch((region.width + 7) / 8, (region.height + 7) / 8, 1);
    if (channel.scratch) recorder->CopyResource(channel.shared.texture.Get(), channel.scratch.Get());
    ComPtr<ID3D11CommandList> commands;
    if (FAILED(recorder->FinishCommandList(FALSE, &commands)) || !commands)
    {
        // What the recorder holds now is unknown: depth stays off rather than run a list twice.
        recorder_.Reset();
        depthBlock_ = kSkipList;
        Skip(kSkipList);
        return false;
    }
    immediate_->ExecuteCommandList(commands.Get(), TRUE);
    return true;
}

// A picker chose another target (or its first).
void State::Picked(bool depthKind, uint64_t key) noexcept
{
    Tracking& t = tracking_;
    Target* const targets = depthKind ? t.depth : t.velocity;
    int found = -1;
    for (int index = 0; index < kMaxTargets && key; ++index)
        if (targets[index].texture && targets[index].key == key) found = index;
    if (key && found < 0) (depthKind ? t.depthPicker : t.velocityPicker).Forget(key);
    (depthKind ? t.mainDepth : t.mainVelocity) = found;
    (depthKind ? gListDepth : gListVelocity).store(found >= 0 && !targets[found].subresource
        ? targets[found].texture.Get() : nullptr, std::memory_order_release);
    (depthKind ? t.depthSegment : t.velocitySegment).Reset();
    if (found < 0 || pickLogs_ >= kMaxPickLogs) return;
    ++pickLogs_;
    const Target& target = targets[found];
    char name[24]{};
    FormatText(target.format, name, sizeof(name));
    LogLine(L"%ls pick #%llu %hs %ux%u samples=%u draws=%u", depthKind ? L"depth" : L"velocity",
        static_cast<unsigned long long>(target.key), name, target.width, target.height, target.samples, target.PickDraws());
}

// Between two frames: the scene's target is the one whose turn comes, or the picker's again once there are no turns.
// Nothing is learned anew: they are alike, and what was learned of the one goes for the other.
void State::TurnDepth() noexcept
{
    Tracking& t = tracking_;
    const uint64_t turn = t.depthTurn;
    t.depthTurn = 0;
    if ((!turn && !t.turning) || t.mainDepth < 0) {
        t.turning = false;
        return;
    }
    const uint64_t key = turn ? turn : t.depthPicker.Main();
    int found = -1;
    for (int index = 0; index < kMaxTargets && key; ++index)
        if (t.depth[index].texture && t.depth[index].key == key) found = index;
    const Target& now = t.depth[t.mainDepth];
    t.turning = turn && found >= 0 && t.depth[found].width == now.width && t.depth[found].height == now.height
        && t.depth[found].format == now.format && t.depth[found].samples == now.samples;
    if (found < 0 || (turn && !t.turning) || found == t.mainDepth) return;
    if (t.turning && !t.turnsLogged) {
        t.turnsLogged = true;
        LogLine(L"%u depth targets are drawn in turns, #%llu after #%llu: each frame's own is the scene's", t.depthTurns.Turns(),
            static_cast<unsigned long long>(t.depth[found].key), static_cast<unsigned long long>(now.key));
    }
    t.mainDepth = found;
    gListDepth.store(!t.depth[found].subresource ? t.depth[found].texture.Get() : nullptr, std::memory_order_release);
}

// The frame's statistics are complete: the pickers choose the targets the next copies are taken from.
void State::CloseStats() noexcept
{
    Tracking& t = tracking_;
    t.statsClosed = true;
    live_policy::DepthUse uses[kMaxTargets];
    size_t count = 0;
    for (const Target& target : t.depth)
        if (target.texture && target.PickDraws()) uses[count++] = live_policy::DepthUse{target.key, target.PickDraws()};
    t.depthTargets = uint32_t(count);
    const uint64_t preferred = graph_.Preferred(false,frame_);
    t.depthTurn = t.depthTurns.Update(uses, count, preferred);
    const uint64_t depthBefore = t.depthPicker.Main();
    // depthturns.1: a frame drawn into the target whose turn it was, with the next one known too, is not the picker's
    // business. With four or more in turns its own choice goes unused long enough for it to take another every third
    // frame, and the capture names the scene's depth by that choice: the feed would start over with it each time.
    const bool onTurn = t.turning && t.depthTurn && depthBefore && t.mainDepth >= 0;
    const uint64_t depthNow = onTurn ? depthBefore : t.depthPicker.Update(uses, count, preferred);
    if (depthNow != depthBefore || (depthNow && t.mainDepth < 0)) Picked(true, depthNow);

    // The same rule for velocity candidates, best rank first and then most draws: the rank is the high part of
    // what the picker compares, so it holds on to its choice in the same way.
    count = 0;
    const engine_motion::Family family = gMotionFamily.load(std::memory_order_acquire);
    for (const Target& target : t.velocity)
        if (target.texture && target.frameDraws && !graph_.feedback.Rejected(target.key, frame_)
            && !engine_motion::NeverVelocity(family, target.format))
            uses[count++] = live_policy::DepthUse{target.key, (target.rank << 24) | (std::min)(target.frameDraws, 0x00FFFFFFu)};
    t.velocityCandidates = uint32_t(count);
    const uint64_t velocityBefore = t.velocityPicker.Main();
    if (graph_.feedback.Rejected(velocityBefore, frame_)) t.velocityPicker.Forget(velocityBefore);
    for (const Target& target : t.velocity)   // picked before the engine was known
        if (target.texture && target.key == velocityBefore && engine_motion::NeverVelocity(family, target.format))
            t.velocityPicker.Forget(velocityBefore);
    const uint64_t velocityNow = t.velocityPicker.Update(uses, count, graph_.Preferred(true,frame_));
    if (velocityNow != velocityBefore || (velocityNow && t.mainVelocity < 0)) Picked(false, velocityNow);
    graph::Candidate pool[kMaxTargets * 2]{};
    size_t size = 0;
    // The one whose turn it was goes by the picker's key here too, or it would be offered as an alternative to itself.
    for (const auto& item : t.depth)
        if (item.texture && item.frameDraws && item.direction.known)
            pool[size++] = {reinterpret_cast<uintptr_t>(item.texture.Get()),
                onTurn && &item == &t.depth[t.mainDepth] ? depthNow : item.key,false,item.PickDraws(),0};
    for (const auto& item : t.velocity)
        if (item.texture && item.frameDraws && !engine_motion::NeverVelocity(family, item.format))
            pool[size++] = {reinterpret_cast<uintptr_t>(item.texture.Get()),item.key,true,item.frameDraws,item.rank};
    probeDepth_ = graph_.Alternative(pool,size,false,depthNow,frame_);
    probeVelocity_ = graph_.Alternative(pool,size,true,velocityNow,frame_);
}

void State::Snapshot() noexcept
{
    const Tracking& t = tracking_;
    Shown shown{};
    shown.valid = true;
    shown.depthTargets = t.depthTargets;
    shown.velocityCandidates = t.velocityCandidates;
    if (t.mainDepth >= 0)
    {
        const Target& target = t.depth[t.mainDepth];
        shown.depthKey = target.key;
        shown.depthFormat = target.format;
        shown.depthWidth = target.width;
        shown.depthHeight = target.height;
        shown.depthSegments = target.segments;
    }
    shown.depthSegmentDraws = t.depthSegment.CapturedDraws();
    shown.depthWhy = t.depthWhy;
    shown.reversedKnown = kept_.direction.known;
    shown.reversed = kept_.direction.reversed;
    if (t.mainVelocity >= 0)
    {
        const Target& target = t.velocity[t.mainVelocity];
        shown.velocityKey = target.key;
        shown.velocityFormat = target.format;
        shown.velocityDraws = target.frameDraws;
    }
    shown.velocityWhy = t.velocityWhy;
    shown.lists = t.lists;
    shown.listsReplayed = t.listsReplayed;
    shown.other = gOtherCalls.load(std::memory_order_relaxed);
    shown.reasons = t.reasons;
    shown.movedViewports = t.movedViewports;
    shown.depthJitter = kept_.depthJitter;
    shown_ = shown;
}

bool State::CaptureFrame(Capture& out) noexcept
{
    Tracking& t = tracking_;
    // optiupscale.4: where the depth stood when this capture came, for the log of a miss below.
    const bool openAtCapture = t.frameOpen;
    const uint32_t liveDepthDraws = t.mainDepth >= 0 ? t.depth[t.mainDepth].segmentDraws : 0;
    const uint32_t frameDepthDraws = t.mainDepth >= 0 ? t.depth[t.mainDepth].frameDraws : 0;
    const uint32_t bestBefore = t.depthSegment.CapturedDraws(), thresholdBefore = t.depthSegment.Threshold();
    const char* const whyBefore = t.depthWhy;
    // OpenRedirect's window ends here, before the bridge copies the back buffer it drew into: at Present (a capture
    // at the scene event comes before the window opens).
    CloseRedirect();
    // The bridge opened what the previous call reported; the handles those replaced can go.
    CloseRetired(false);
    if (t.frameOpen)
    {
        FlushDraws();
        if (!t.statsClosed) CloseStats();
        // A segment nothing ended is complete now. For depth this is its only chance when the game never clears
        // the target before Present; when it does, the copy was taken at that clear.
        if (t.mainDepth >= 0) EndDepthSegment(t.mainDepth, "present", true);
        const bool matchingDepth = gameFrame_ == frame_ ||
            (t.mainDepth >= 0 && primary_.copy.key == t.depth[t.mainDepth].key);
        if (matchingDepth && primary_.copy.texture && primary_.copy.frame == frame_ && ConvertDepth(primary_))
        {
            depthFreshFrame_ = frame_;
            kept_.depthKey = primary_.copy.key;
            kept_.depthDraws = primary_.copy.draws;
            kept_.depthJitter = primary_.copy.jitter;
            kept_.direction = primary_.copy.direction;
        }
        if (t.mainVelocity >= 0)
        {
            EndVelocitySegment(t.mainVelocity, "present", true);
            const Target& target = t.velocity[t.mainVelocity];
            if (gameFrame_ != frame_ && velocityFreshFrame_ == frame_) {
                if (kept_.velocityKey == target.key) kept_.velocityDraws = target.frameDraws;
                else velocityFreshFrame_ = 0;
            }
        }
        if (gameFrame_ != frame_) {
            if (probeDepth_ && depthFreshFrame_ == frame_) {
                for (int i = 0; i < kMaxTargets; ++i)
                    if (t.depth[i].key == probeDepth_ && t.depth[i].segmentDraws) EndDepthSegment(i,"probe",true);
                if (secondary_.copy.key == probeDepth_ && secondary_.copy.frame == frame_ && ConvertDepth(secondary_))
                    otherDepthFrame_ = frame_;
            }
            if (probeVelocity_ && velocityFreshFrame_ == frame_)
                for (int i = 0; i < kMaxTargets; ++i)
                    if (t.velocity[i].key == probeVelocity_ && t.velocity[i].segmentDraws) EndVelocitySegment(i,"probe",true);
        }
        t.frameOpen = false;
        Snapshot();
    }
    drawnColour_.Reset();   // no reference to a view of the game's is kept past the frame (its back buffer's above all)

    if (primary_.shared.texture)
    {
        out.depth.handle = primary_.shared.handle;
        out.depth.generation = primary_.shared.generation;
        out.depth.width = primary_.shared.width;
        out.depth.height = primary_.shared.height;
        out.depth.format = primary_.shared.format;
    }
    out.depthFresh = depthFreshFrame_ == frame_;
    // optiupscale.4: a depth older than its frame, with why (frame closed by an earlier capture, a segment below the
    // threshold, nothing drawn since), the first kDepthMissLogs and then every 2 s. The Forest on OptiScaler's route,
    // 6 Dec: every other frame's depth was not this frame's, so DLSS warmed up again every frame for minutes.
    if (primary_.shared.texture && t.mainDepth >= 0)
    {
        if (out.depthFresh) ++depthFreshCaptures_;
        else
        {
            ++depthMissedCaptures_;
            const ULONGLONG now = GetTickCount64();
            if (depthMissedCaptures_ <= kDepthMissLogs || now - depthMissMs_ >= 2000)
            {
                depthMissMs_ = now;
                // depthmiss.1: whether the scene was drawn in shorter stretches this time, or into another target.
                wchar_t others[160] = L"none";
                size_t used = 0;
                for (int i = 0; i < kMaxTargets && used < std::size(others) - 1; ++i) {
                    const Target& other = t.depth[i];
                    if (i == t.mainDepth || !other.texture || !other.frameDraws) continue;
                    const int wrote = _snwprintf_s(others + used, std::size(others) - used, _TRUNCATE, L"%ls#%llu:%u/%u", used ? L" " : L"",
                        static_cast<unsigned long long>(other.key), other.frameDraws, other.segments);
                    if (wrote < 0) break;
                    used += size_t(wrote);
                }
                LogLine(L"depth at capture not this frame's (frame %llu, copy of frame %llu; %llu captured, %llu missed): "
                    L"frame_open=%d live_segment=%u frame_draws=%u frame_best=%u threshold=%u copied_at=%hs longest=%u of the %u a "
                    L"scene takes, segments=%u, others (draws/segments) %ls",
                    static_cast<unsigned long long>(frame_), static_cast<unsigned long long>(primary_.copy.frame),
                    static_cast<unsigned long long>(depthFreshCaptures_), static_cast<unsigned long long>(depthMissedCaptures_),
                    openAtCapture, liveDepthDraws, frameDepthDraws, bestBefore, thresholdBefore,
                    whyBefore ? whyBefore : "-", t.depthSegment.Largest(), live_policy::kMinSceneDraws,
                    t.depth[t.mainDepth].segments, others);
            }
        }
    }
    out.reversedKnown = kept_.direction.known;
    out.reversed = kept_.direction.reversed;
    out.depthKey = t.turning && t.depthPicker.Main() ? t.depthPicker.Main() : kept_.depthKey;
    out.depthDraws = kept_.depthDraws;
    // What the draws into that depth really ran through. The offset stays (0, 0) when none of them was moved.
    out.jittered = kept_.depthJitter.moved != 0;
    if (out.jittered) UnpackJitter(kept_.depthJitter.offset, out.jitterX, out.jitterY);
    out.jitterMixed = kept_.depthJitter.Mixed();
    if (sharedVelocity_.texture)
    {
        out.velocity.handle = sharedVelocity_.handle;
        out.velocity.generation = sharedVelocity_.generation;
        out.velocity.width = sharedVelocity_.width;
        out.velocity.height = sharedVelocity_.height;
        out.velocity.format = sharedVelocity_.format;
    }
    out.velocityFormat = kept_.velocityFormat;
    out.velocityFresh = velocityFreshFrame_ == frame_;
    const auto share = [](const Shared& s) noexcept {
        return SharedTexture{s.handle,s.generation,s.width,s.height,s.format};
    };
    if (out.depthFresh && otherDepthFrame_ == frame_ && secondary_.copy.key == probeDepth_) {
        out.otherDepth = share(secondary_.shared);
        out.otherDepthKey = probeDepth_;
        out.otherReversed = secondary_.copy.direction.reversed;
    }
    if (out.velocityFresh && otherVelocityFrame_ == frame_ && copiedVelocity_ == probeVelocity_) {
        out.otherVelocity = share(otherVelocity_);
        out.otherVelocityKey = probeVelocity_;
    }
    out.velocityKey = kept_.velocityKey;
    out.velocityDraws = kept_.velocityDraws;
    out.depthTargets = t.depthTargets;
    out.velocityCandidates = t.velocityCandidates;
    out.taaLeftOut = taaLeftOutFrame_ == frame_;
    out.taaKept = taaSeenFrame_ == frame_ && !out.taaLeftOut;
    if (out.taaLeftOut)
    {
        out.gameJitterX = gameJitterX_;
        out.gameJitterY = gameJitterY_;
    }
    out.gameJitterPeriod = constants_.jitter.found ? constants_.jitter.period : 0;
    out.regionPart = depthRegion_.part;
    out.regionWidth = depthRegion_.width;
    out.regionHeight = depthRegion_.height;
    // The game's own ClipToPrevClip, read from its view buffer at this frame's anti-aliasing pass (ue4view.1).
    out.cameraKnown = view_.frame == frame_ && view_.view.found && view_.view.cameraKnown;
    if (out.cameraKnown) std::memcpy(out.camera, view_.view.camera, sizeof(out.camera));
    // Unity's camera at this frame's depth draws against the frame before's (unityview.1), where Unreal's gave none: in
    // the depth's own rows, which the feed turns to the composer's.
    out.cameraStored = false;
    if (gCameraRead.load(std::memory_order_acquire))
    {
        PickSceneCamera();
        if (!out.cameraKnown && camera_.cameraFrame == frame_)
        {
            out.cameraKnown = true;
            out.cameraStored = true;
            std::memcpy(out.camera, camera_.camera, sizeof(out.camera));
        }
    }
    // V1.8: what the game handed XeSS this frame, and what it declared with it.
    if (gameFrame_ == frame_)
    {
        out.gameInput = game_.runtime;
        out.gameScaleX = game_.scaleX;
        out.gameScaleY = game_.scaleY;
        out.jitterDeclared = true;
        out.gameJitterX = game_.jitterX;
        out.gameJitterY = game_.jitterY;
        out.gameReset = game_.reset;
        out.taaKept = false;
    }
    for (Retired& slot : retired_) slot.published = slot.handle != nullptr;
    return out.depth.handle || out.velocity.handle;
}

// V1.8 game inputs: the game's XeSS call's depth and vectors as this frame's capture (live_d3d11.h OfferGameInput).
bool State::OfferGameInput(const GameInput& in, const char*& why) noexcept
{
    const auto refuse = [&](const char* reason) { why = reason; return false; };
    if (!tracking_.frameOpen) return refuse("no_open_frame");
    if (!in.runtime || !in.depth || !in.motion || in.depth == in.motion) return refuse("incomplete");
    ComPtr<ID3D11Texture2D> depth, motion;
    if (FAILED(in.depth->QueryInterface(IID_PPV_ARGS(&depth))) || !depth
        || FAILED(in.motion->QueryInterface(IID_PPV_ARGS(&motion))) || !motion)
        return refuse("no_texture");
    const auto owned = [&](ID3D11Texture2D* texture) {
        ComPtr<ID3D11Device> device;
        texture->GetDevice(&device);
        if (device.Get() == device_.Get()) return true;
#if !defined(MFG_SCENEFEED_TESTING)
        // MFG Unlock: a texture answers with ReShade's device. The devices are compared, not their contexts: DirectX 11
        // keeps a context's table outside any image, which Unwrap refuses.
        ComPtr<ID3D11Device> native, ours;
        if (!device || !single_overlay::native::Unwrap(device.Get(), native) || !native) return false;
        if (native.Get() == device_.Get()) return true;
        return single_overlay::native::Unwrap(device_.Get(), ours) && ours.Get() == native.Get();
#endif
        return false;
    };
    if (!owned(depth.Get()) || !owned(motion.Get()))
        return refuse("another_device");
    D3D11_TEXTURE2D_DESC depthDesc{}, motionDesc{};
    depth->GetDesc(&depthDesc);
    motion->GetDesc(&motionDesc);
    if (in.colourDepth) depthDesc.Format = live_policy::HandedDepthFormat(depthDesc.Format);
    // Whole single-sampled textures of the call's sizes: the observer copies textures whole.
    if (depthDesc.ArraySize != 1 || motionDesc.ArraySize != 1
        || depthDesc.SampleDesc.Count != 1 || motionDesc.SampleDesc.Count != 1 || depthDesc.Width != in.depthWidth
        || depthDesc.Height != in.depthHeight || motionDesc.Width != in.motionWidth || motionDesc.Height != in.motionHeight)
        return refuse("texture_size");
    const DXGI_FORMAT velocityView = live_policy::TypedVelocityFormat(motionDesc.Format);
    if (live_policy::DepthCopyFormat(depthDesc.Format) == DXGI_FORMAT_UNKNOWN) return refuse("depth_format");
    if (velocityView == DXGI_FORMAT_UNKNOWN) return refuse("vector_format");
    // The two copies must both belong to this call. A failure must not
    // inherit a generic capture or the preceding call's stamp.
    primary_.copy.frame = depthFreshFrame_ = velocityFreshFrame_ = 0;
    gameFrame_ = frame_;
    game_ = in;
    game_.depth = game_.motion = nullptr;   // not kept past the call
    constexpr uint64_t kGameKey11 = 0x47414d4531310000ull;
    Target source{};
    source.texture = depth;
    source.key = kGameKey11 | in.runtime;
    source.width = depthDesc.Width;
    source.height = depthDesc.Height;
    source.format = depthDesc.Format;
    source.frameDraws = source.segmentDraws = 1;
    source.direction.known = in.invertedKnown;
    source.direction.reversed = in.inverted;
    CopyDepth(source, 1, JitterUse{}, "game_input", primary_);
    Target vectors{};
    vectors.texture = motion;
    vectors.key = (kGameKey11 | in.runtime) + 0x100;
    vectors.width = motionDesc.Width;
    vectors.height = motionDesc.Height;
    vectors.format = velocityView;
    vectors.frameDraws = 1;
    CopyVelocity(vectors, "game_input");
    if (primary_.copy.frame == frame_ && primary_.copy.key == source.key
        && velocityFreshFrame_ == frame_ && kept_.velocityKey == vectors.key) return true;
    primary_.copy.frame = velocityFreshFrame_ = gameFrame_ = 0;
    return refuse("copy");
}

void State::EndFrame() noexcept
{
    if (scaleUrp_) {
        auto& stats = scaleStats_;
        if (++stats.frames == 16 || stats.frames == 48)
            LogLine(L"Unity URP blit %ux%u -> %ux%u frames=%u depth=%u native=%u plain=%u missing=%u ambiguous=%u "
                L"declared=%u direct=%u intermediate=%u linked=%u calls=%u", scaleWidth_, scaleHeight_, outputWidth_, outputHeight_,
                stats.frames, stats.depth, stats.native, stats.plain, stats.missing, stats.ambiguous, stats.declared, stats.direct,
                stats.offscreen, stats.forwarded, stats.calls);
        blit_.Next();
    }
    overlay_.Clear();
    Tracking& t = tracking_;
    CloseRedirect();
    LogDrawDiagnosis();
    if (t.frameOpen)
    {
        // A frame nobody captured still teaches the pickers.
        FlushDraws();
        if (!t.statsClosed) CloseStats();
        Snapshot();
    }
    drawnColour_.Reset();
    redirectShown_ = redirectFrame_;
    redirectFrame_ = RedirectShown{};
    // Whatever ran on the context between CaptureFrame and here was the presentation, not the game's frame.
    gPendingDraws.store(0, std::memory_order_relaxed);
    gOtherCalls.store(0, std::memory_order_relaxed);
    t.depthSegment.EndFrame();
    t.velocitySegment.EndFrame();
    t.boundDepth = -1;
    t.boundDepthUntracked = false;
    t.boundVelocityCount = 0;
    for (int index = 0; index < kMaxTargets; ++index)
    {
        Target& depth = t.depth[index];
        depth.frameDraws = depth.heldDraws = depth.segmentDraws = depth.segments = 0;
        depth.jitter = JitterUse{};
        if (depth.texture && index != t.mainDepth && frame_ - depth.seenFrame > kForgetFrames)
        {
            t.depthPicker.Forget(depth.key);
            depth = Target{};
        }
        Target& velocity = t.velocity[index];
        velocity.frameDraws = velocity.segmentDraws = velocity.segments = 0;
        if (velocity.texture && index != t.mainVelocity && frame_ - velocity.seenFrame > kForgetFrames)
        {
            t.velocityPicker.Forget(velocity.key);
            velocity = Target{};
        }
    }
    t.depthTargets = t.velocityCandidates = 0;
    t.lists = t.listsReplayed = 0;
    t.heldVelocity = 0;
    t.movedViewports = 0;
    t.reasons = 0;
    t.depthWhy = t.velocityWhy = "none";
    t.statsClosed = false;
    CloseRetired(false);
    // The textures this frame drew into are the next frame's previous ones.
    std::memcpy(effects_.before, effects_.drawn, sizeof(effects_.drawn));
    effects_.beforeCount = effects_.drawnCount;
    effects_.drawnCount = effects_.madeCount = 0;
    if (tracedFrame_ != frame_) graph_.Finish(0, nullptr, 0, frame_);
    graph_.trace.Reset();
    ReadConstants();
    ++frame_;
    pathOn_ = frame_ >= pathNext_ && pathLogs_ < 24;
    pathPictureCount_ = pathViewCount_ = 0;
    t.frameOpen = true;
    TurnDepth();
    Resync();
    // The targets may have changed without a call the hooks see, the pickers may have chosen another scene depth,
    // and SetJitter may have been given the next frame's offset: what stays bound into that frame is drawn with it.
    if (gJitterLive.load(std::memory_order_acquire)) SettleViewports();
}

void State::Describe(char* text, size_t count) const noexcept
{
    const Shown& shown = shown_;
    if (!shown.valid)
    {
        snprintf(text, count, "d3d11 attached %ux%u, no frame yet", outputWidth_, outputHeight_);
        return;
    }
    char depthName[24]{}, velocityName[24]{}, skipped[192]{};
    FormatText(shown.depthFormat, depthName, sizeof(depthName));
    FormatText(shown.velocityFormat, velocityName, sizeof(velocityName));
    size_t used = 0;
    for (size_t bit = 0; bit < std::size(kSkipNames); ++bit)
    {
        if (!(shown.reasons & (1u << bit))) continue;
        const size_t length = std::strlen(kSkipNames[bit]);
        if (used + length + 2 > sizeof(skipped)) break;
        if (used) skipped[used++] = ',';
        std::memcpy(skipped + used, kSkipNames[bit], length);
        used += length;
    }
    if (!used) skipped[used++] = '-';
    skipped[used] = '\0';
    // jit: the viewports put on the context in moved form that frame, then what CaptureFrame said of the depth it
    // handed over. Viewports moved but an offset of 0,0: the moved ones did not reach the draws that wrote the depth.
    float jitterX = 0.0f, jitterY = 0.0f;
    if (shown.depthJitter.moved) UnpackJitter(shown.depthJitter.offset, jitterX, jitterY);
    // deferred: command lists the immediate context executed; replayed: of them, those whose notes were replayed (the
    // rest were not seen recording).
    snprintf(text, count,
        "d3d11 depth=%u pick=#%llu %s %ux%u seg=%u/%u copied=%s rev=%s vel=%u pick=#%llu %s draws=%u copied=%s deferred=%u replayed=%u"
        " other=%u skip=%s jit=%u@%.3f,%.3f%s",
        shown.depthTargets, static_cast<unsigned long long>(shown.depthKey), depthName, shown.depthWidth, shown.depthHeight,
        shown.depthSegmentDraws, shown.depthSegments, shown.depthWhy, !shown.reversedKnown ? "?" : shown.reversed ? "1" : "0",
        shown.velocityCandidates, static_cast<unsigned long long>(shown.velocityKey), velocityName, shown.velocityDraws,
        shown.velocityWhy, shown.lists, shown.listsReplayed, shown.other, skipped, shown.movedViewports, double(jitterX),
        double(jitterY), shown.depthJitter.Mixed() ? " mixed" : "");
}

// The last frame's OpenRedirect window: source -> target, binds redirected, depth stand-ins made, and the game's
// draws, clears and discards of the target left out.
void State::DescribeRedirect(char* text, size_t count) const noexcept
{
    const RedirectShown& redirect = redirectShown_;
    const unsigned long long held = static_cast<unsigned long long>(gHeldDraws.load(std::memory_order_relaxed));
    if (!redirect.windows)
        snprintf(text, count, "ui=none");
    else
        snprintf(text, count, "ui=%ux%u->%ux%u reads_swapped=%u camera_binds=%u screen_binds=%u depth=%u clears=%u discards=%u "
            "stretched=%u%s%s", redirect.sourceWidth, redirect.sourceHeight, redirect.targetWidth, redirect.targetHeight,
            redirect.substitutions, redirect.cameraBinds, redirect.binds, redirect.depths, redirect.clears, redirect.discards,
            redirect.stretched,
            redirect.failed ? " CLOSED_EARLY=" : "", redirect.failed ? redirect.why : "");
    // The game's motion blur and temporal anti-aliasing (SetGameEffects): found / left out, and refused copies if any.
    const auto blur = uint32_t(live_policy::GameEffect::eMotionBlur), taa = uint32_t(live_policy::GameEffect::eTemporalAa);
    const size_t used = strnlen(text, count);
    if (used + 1 < count)
        snprintf(text + used, count - used, " fullscreen_unjittered=%llu scene_quads=%llu quads_reading_picture=%llu "
            "game_blur=%llu/%llu game_taa=%llu/%llu%s", held,
            static_cast<unsigned long long>(gSceneQuads.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(gReadingQuads.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(effectSeen_[blur]), static_cast<unsigned long long>(effectLeft_[blur]),
            static_cast<unsigned long long>(effectSeen_[taa]), static_cast<unsigned long long>(effectLeft_[taa]),
            effectRefused_[blur] || effectRefused_[taa] ? " GAME_EFFECT_COPY_REFUSED" : "");
    // Full-screen draws judged, and of them those that read the vectors or an image made from them (alpha.23).
    const size_t judged = strnlen(text, count);
    if (judged + 1 < count)
        snprintf(text + judged, count - judged, " fs_judged=%llu fs_vectors=%llu cs_judged=%llu cs_vectors=%llu",
            static_cast<unsigned long long>(fullscreenJudged_), static_cast<unsigned long long>(fullscreenVectors_),
            static_cast<unsigned long long>(computeJudged_), static_cast<unsigned long long>(computeVectors_));
    // The scene's part of its targets, and Unreal's anti-aliasing pass DLSS took the place of / did not (alpha.29).
    const size_t region = strnlen(text, count);
    if (region + 1 < count)
        snprintf(text + region, count - region, " region=%ux%u%s taa_event=%llu/%llu", depthRegion_.width, depthRegion_.height,
            depthRegion_.part ? "(part)" : "", static_cast<unsigned long long>(taaEvents_),
            static_cast<unsigned long long>(taaEventMisses_));
    // How many of each were refused (blur/taa).
    const size_t after = strnlen(text, count);
    if ((effectRefused_[blur] || effectRefused_[taa]) && after + 1 < count)
        snprintf(text + after, count - after, "=%llu/%llu", static_cast<unsigned long long>(effectRefused_[blur]),
            static_cast<unsigned long long>(effectRefused_[taa]));
    // The anti-aliasing pass's constants: frames read, gaps (no copy free), reads that waited.
    const size_t end = strnlen(text, count);
    if (effectSeen_[taa] && end + 1 < count)
        snprintf(text + end, count - end, " taa_constants=%llu/%llu/%llu", static_cast<unsigned long long>(constants_.read),
            static_cast<unsigned long long>(constants_.gaps), static_cast<unsigned long long>(constants_.waited));
    // Whether the last frame's picture before the interface was kept (screenlayers.2), or the last thing against it.
    const size_t split = strnlen(text, count);
    if (split + 1 < count) snprintf(text + split, count - split, " before_interface=%s", splitShown_);
}

// Everything held for the attached context goes; the counters that keep keys and generations unique stay.
void State::Release() noexcept
{
    attached_ = false;
    scaleHandler_ = nullptr;
    scaleUrp_ = false;
    blit_ = {};
    scaleStats_ = {};
    overlay_.Clear();
    splitWhy_ = splitShown_ = "-";
    boundOutput_ = nextDisplay_ = 0;
    std::memset(displayed_,0,sizeof(displayed_));
    gOutputBound.store(false,std::memory_order_relaxed);
    gListDepth.store(nullptr, std::memory_order_release);
    gListVelocity.store(nullptr, std::memory_order_release);
    tracking_ = Tracking{};
    graph_ = {};
    tracedFrame_ = 0;
    primary_.copy = DepthCopy{};
    CloseRetired(true);
    for (Shared* shared : {&primary_.shared, &sharedVelocity_, &secondary_.shared, &otherVelocity_, &beforeUi_})
    {
        if (shared->handle) CloseHandle(shared->handle);
        *shared = Shared{};
    }
    secondary_ = {};
    otherVelocityFrame_ = otherDepthFrame_ = probeVelocity_ = probeDepth_ = 0;
    primary_.target.Reset();
    primary_.scratch.Reset();
    kept_ = Kept{};
    shown_ = Shown{};
    depthFreshFrame_ = velocityFreshFrame_ = 0;
    // No call is made on the context here: viewports it still holds in moved form stay until the game sets its own, and
    // so do views of the redirect's (the next bind of the game's replaces them).
    redirect_ = Redirect{};
    screen_ = live_policy::ScreenTexture{};
    gRedirectLive.store(false, std::memory_order_seq_cst);
    gSkipDraws.store(false, std::memory_order_seq_cst);
    for (RedirectDepth& entry : redirectDepth_) entry = RedirectDepth{};
    ui_.Reset();
    uiWidth_ = uiHeight_ = 0;
    uiFormat_ = DXGI_FORMAT_UNKNOWN;
    redirectFrame_ = redirectShown_ = RedirectShown{};
    // What the effects remember is of this device; the constants are taken again after the next attach.
    effects_ = EffectsFrame{};
    for (TaaConstants::Pending& pending : constants_.pending)
    {
        for (ComPtr<ID3D11Buffer>& staging : pending.staging) staging.Reset();
        pending.frame = 0;
    }
    for (TaaConstants::Entry& entry : constants_.history) entry.frame = 0;
    constants_.lastTaken = 0;
    constants_.logged = constants_.searchLogged = false;
    constants_.jitter = live_policy::GameJitterFind{};
    constants_.misses = 0;
    tone_ = ToneWatch{};
    // The view buffer is looked for again on the next device; copies already made are no part of its frames. So is
    // Unity's camera (unityview.1).
    for (std::atomic<uint32_t>& size : gViewSizes) size.store(0, std::memory_order_relaxed);
    ForgetCameraSizes();
    gViewWatch.store(false, std::memory_order_release);
    camera_ = CameraTally{};
    AcquireSRWLockExclusive(&gViews.lock);
    for (ViewStore::Pending& pending : gViews.pending) pending = ViewStore::Pending{};
    gViewMapped.store(0, std::memory_order_release);
    const uint64_t viewWrites = gViews.writes;
    ReleaseSRWLockExclusive(&gViews.lock);
    {
        const ViewRead counts = view_;
        view_ = ViewRead{};
        view_.lastWritten = viewWrites;
        view_.reads = counts.reads;
        view_.cameras = counts.cameras;
        view_.agree = counts.agree;
        view_.differ = counts.differ;
    }
    boundColour_ = nullptr;
    drawnColour_.Reset();
    viewportCount_ = 0;
    viewportsKnown_ = false;
    movedMask_ = 0;
    movedBy_ = 0;
    swapping_ = false;
    depthBlock_ = 0;
    convert_.Reset();
    narrow_.Reset();
    wide_.Reset();
    wideRead_.Reset();
    narrowWrite_.Reset();
    narrowFailed_ = false;
    convertMs_.Reset();
    depthParams_.Reset();
    recorder_.Reset();
    immediate1_.Reset();
    immediate_.Reset();
    device_.Reset();
    outputWidth_ = outputHeight_ = 0;
}

// ---- The game's own motion blur and temporal anti-aliasing (SetGameEffects) ----
// A tag follows the D3D object, including on drivers which immediately
// recycle COM addresses. All callers hold gLock and own a live reference to
// the incoming resource. Failed metadata reads/writes give no evidence.
constexpr GUID kEffectIdentity = {0x863a92d7,0xc089,0x4d89,{0xad,0x39,0x25,0x36,0xc4,0xb2,0xb4,0x51}};
uint64_t EffectSerial(ID3D11DeviceChild* resource, bool create) noexcept
{
    uint64_t serial = 0;
    UINT bytes = sizeof(serial);
    const HRESULT hr = resource->GetPrivateData(kEffectIdentity, &bytes, &serial);
    if (hr == S_OK && bytes == sizeof(serial)) return serial;
    if (!create || hr != DXGI_ERROR_NOT_FOUND) return 0;
    static uint64_t last = 0;  // survives observer detach/re-attach
    if (last == UINT64_MAX) return 0;
    serial = ++last;
    return SUCCEEDED(resource->SetPrivateData(kEffectIdentity, sizeof(serial), &serial)) ? serial : 0;
}

// 1 + where `texture` is in `list` (0: not in it). In a list TouchTexture keeps, the latest is last.
uint32_t TextureOrder(const State::EffectTexture* list, uint32_t count, ID3D11Resource* texture) noexcept
{
    for (uint32_t index = 0; index < count; ++index)
        if (list[index].address == texture)
            return list[index].serial == EffectSerial(texture, false) ? index + 1 : 0;
    return 0;
}

bool HasTexture(const State::EffectTexture* list, uint32_t count, ID3D11Resource* texture) noexcept
{
    return texture && TextureOrder(list, count, texture) != 0;
}

void AddTexture(State::EffectTexture* list, uint32_t& count, uint32_t room, ID3D11Resource* texture) noexcept
{
    if (!texture || count >= room) return;
    const uint64_t serial = EffectSerial(texture, true);
    if (!serial) return;
    for (uint32_t i = 0; i < count; ++i)
        if (list[i].address == texture) { list[i].serial = serial; return; }
    list[count++] = {texture, serial};
}

// `texture` to the end of `list`, its latest place (what this frame drew into, the latest last; alpha.25). A full list
// lets go of its oldest.
void TouchTexture(State::EffectTexture* list, uint32_t& count, uint32_t room, ID3D11Resource* texture) noexcept
{
    if (!texture || !room) return;
    const uint64_t serial = EffectSerial(texture, true);
    if (!serial) return;
    uint32_t at = 0;
    while (at < count && list[at].address != texture) ++at;
    if (at == count && count < room) ++count;
    else if (at == count) at = 0;
    for (uint32_t next = at + 1; next < count; ++next) list[next - 1] = list[next];
    list[count - 1] = {texture, serial};
}

// Whether a copy can take one texture's content to another of these formats.
bool CopyFamily(DXGI_FORMAT from, DXGI_FORMAT to) noexcept
{
    if (from == to) return true;
    const DXGI_FORMAT group = TypelessOf(from);
    return group != DXGI_FORMAT_UNKNOWN && group == TypelessOf(to);
}

// What the draws since the last bind went to was drawn into this frame. The views are the ones the context holds.
void State::NoteDrawn() noexcept
{
    EffectsFrame& e = effects_;
    graph::Step geometry;
    if (tracking_.boundDepth >= 0 && tracking_.boundDepthWrites) {
        geometry.depth = reinterpret_cast<uintptr_t>(tracking_.depth[tracking_.boundDepth].texture.Get());
        geometry.preserves = true;
    }
    for (const void* bound : tracking_.lastRtv)
    {
        if (!bound) continue;
        ComPtr<ID3D11Resource> resource;
        static_cast<ID3D11RenderTargetView*>(const_cast<void*>(bound))->GetResource(&resource);
        TouchTexture(e.drawn, e.drawnCount, kEffectTextures, resource.Get());
        if (geometry.depth) geometry.Write(reinterpret_cast<uintptr_t>(resource.Get()));
    }
    graph_.trace.Record(geometry);
}

bool PlainPixelTarget(ID3D11DeviceContext* context, uint32_t width, uint32_t height, bool fullscreen = false,
    bool urp = false) noexcept;

bool State::RecordPass(bool compute, const live_policy::EffectRead* reads, uint32_t rc,
    const live_policy::EffectWrite* writes, uint32_t wc) noexcept
{
    if (!rc || !wc) return false;
    auto step = graph::Describe(compute, 0, reads, rc, writes, wc);
    // unrealup.2: a draw this small is a full-screen pass or a piece of the interface. One that blends, or whose viewport
    // is a part of the target, leaves what was there: taken for a replacement, the last piece of a game's interface was
    // all the trace found behind the picture shown (Prey: in play, never in its menus).
    if (!compute) {
        step.preserves = !PlainPixelTarget(immediate_.Get(), writes[0].width, writes[0].height, true, true);
        if (step.preserves) ++drawnOver_;
        else replaced_[replacedNext_++ % std::size(replaced_)] = {writes[0].id, rc, reads[0].width, reads[0].height, reads[0].format};
    }
    if (step.temporal) {
        if (compute) {
            ComPtr<ID3D11ComputeShader> shader;
            immediate_->CSGetShader(&shader, nullptr, nullptr);
            step.pipeline = reinterpret_cast<uintptr_t>(shader.Get());
        } else {
            ComPtr<ID3D11PixelShader> shader;
            immediate_->PSGetShader(&shader, nullptr, nullptr);
            step.pipeline = reinterpret_cast<uintptr_t>(shader.Get());
        }
    }
    const size_t before = graph_.trace.Size();
    graph_.trace.Record(step);
    if (pathOn_) NotePath(compute, before, reads, rc, writes, wc);
    const auto& t = tracking_;
    return t.mainDepth >= 0 && t.mainVelocity >= 0 && t.depth[t.mainDepth].frameDraws
        && t.velocity[t.mainVelocity].frameDraws && !graph_.trace.Incomplete()
        && graph_.Accepts(step, t.depth[t.mainDepth].key, t.velocity[t.mainVelocity].key);
}

void State::NotePath(bool compute, size_t before, const live_policy::EffectRead* reads, uint32_t rc,
    const live_policy::EffectWrite* writes, uint32_t wc) noexcept
{
    const auto note = [&](graph::Id id, uint32_t width, uint32_t height, DXGI_FORMAT format) {
        for (uint32_t i = 0; i < pathPictureCount_; ++i) if (pathPictures_[i].id == id) return;
        if (id && pathPictureCount_ < std::size(pathPictures_))
            pathPictures_[pathPictureCount_++] = PathPicture{id, width, height, uint32_t(format)};
    };
    for (uint32_t i = 0; i < rc; ++i) note(reads[i].id, reads[i].width, reads[i].height, reads[i].format);
    for (uint32_t i = 0; i < wc; ++i) note(writes[i].id, writes[i].width, writes[i].height, writes[i].format);
    if (compute || graph_.trace.Size() == before) return;
    D3D11_VIEWPORT view{};
    UINT count = 1;
    immediate_->RSGetViewports(&count, &view);
    if (!count) return;
    // The latest ones matter: the oldest place is written over.
    pathViews_[pathViewCount_++ % std::size(pathViews_)] = PathView{before, view.TopLeftX, view.TopLeftY, view.Width, view.Height};
}

void State::TracePath(ID3D11Texture2D* target) noexcept
{
    constexpr size_t kPasses = 28;
    constexpr uint32_t kMaxLogs = 24;
    const auto& trace = graph_.trace;
    const Tracking& t = tracking_;
    pathOn_ = false;
    if (t.mainDepth < 0 || t.depth[t.mainDepth].frameDraws < live_policy::kMinSceneDraws || trace.Incomplete() || !trace.Size()) {
        pathNext_ = frame_ + 60;   // a menu or a loading screen: soon again
        return;
    }
    pathNext_ = frame_ + 300;
    const size_t first = trace.Size() > kPasses ? trace.Size() - kPasses : 0;
    const auto viewOf = [&](size_t step) -> const PathView* {
        const uint32_t kept = (std::min)(pathViewCount_, uint32_t(std::size(pathViews_)));
        for (uint32_t i = 0; i < kept; ++i) if (pathViews_[i].step == step && pathViews_[i].width > 0) return &pathViews_[i];
        return nullptr;
    };
    const auto pictureOf = [&](graph::Id id) -> const PathPicture* {
        for (uint32_t i = 0; i < pathPictureCount_; ++i) if (pathPictures_[i].id == id) return &pathPictures_[i];
        return nullptr;
    };
    // The same path as the last one written says nothing new.
    uint64_t shape = 1469598103934665603ull;
    for (size_t at = first; at < trace.Size(); ++at) {
        const graph::Step& step = trace.At(at);
        shape = graph::Mix(graph::Mix(graph::Mix(shape, uint64_t(step.kind)), step.reads), step.writes);
        if (const PathView* view = viewOf(at)) shape = graph::Mix(graph::Mix(shape, uint64_t(view->width)), uint64_t(view->height));
    }
    if (shape == pathShape_ || pathLogs_ >= kMaxLogs) return;
    pathShape_ = shape;
    ++pathLogs_;
    graph::Id names[96]{};
    uint32_t nameCount = 0;
    char line[600]{};
    size_t used = 0;
    const auto add = [&](const char* format, auto... values) {
        if (used + 1 >= sizeof(line)) return;
        const int wrote = snprintf(line + used, sizeof(line) - used, format, values...);
        if (wrote > 0) used = (std::min)(sizeof(line) - 1, used + size_t(wrote));
    };
    const auto name = [&](graph::Id id) {
        if (id == reinterpret_cast<graph::Id>(target)) { add(" SCREEN"); return; }
        if (id == reinterpret_cast<graph::Id>(t.depth[t.mainDepth].texture.Get())) { add(" DEPTH"); return; }
        if (t.mainVelocity >= 0 && id == reinterpret_cast<graph::Id>(t.velocity[t.mainVelocity].texture.Get())) { add(" VECTORS"); return; }
        uint32_t at = 0;
        while (at < nameCount && names[at] != id) ++at;
        const bool fresh = at == nameCount;
        if (fresh && nameCount < std::size(names)) names[nameCount++] = id;
        add(" p%u", at + 1);
        const PathPicture* const picture = fresh ? pictureOf(id) : nullptr;
        if (picture) add("(%ux%u/%u)", picture->width, picture->height, picture->format);
    };
    static constexpr const char* kKinds[] = {"geometry", "draw", "compute", "copy", "resolve", "clear"};
    const live_policy::SceneRegion region = FrameRegion(t.depth[t.mainDepth].width, t.depth[t.mainDepth].height);
    LogLine(L"path to the screen %u: frame=%llu passes %zu to %zu of %zu, scene %ux%u%hs in %ux%u", pathLogs_,
        static_cast<unsigned long long>(frame_), first + 1, trace.Size(), trace.Size(), region.width, region.height,
        region.part ? " (part)" : "", t.depth[t.mainDepth].width, t.depth[t.mainDepth].height);
    for (size_t at = first; at < trace.Size(); ++at) {
        const graph::Step& step = trace.At(at);
        used = 0;
        line[0] = '\0';
        for (uint32_t i = 0; i < step.reads; ++i) {
            name(step.read[i]);
            if (step.historical & (1u << i)) add("*");
        }
        add(" ->");
        for (uint32_t i = 0; i < step.writes; ++i) name(step.write[i]);
        if (const PathView* view = viewOf(at))
            add(" | view %.0f,%.0f %.0fx%.0f", double(view->left), double(view->top), double(view->width), double(view->height));
        LogLine(L"path %u.%zu %hs%hs%hs:%hs", pathLogs_, at + 1, kKinds[size_t(step.kind) % std::size(kKinds)],
            step.temporal ? " temporal" : "", step.clipped ? " (more than shown)" : "", line);
    }
}

void State::Displayed(ID3D11Texture2D* target) noexcept
{
    presented_ = reinterpret_cast<uintptr_t>(target);
    if (tracedFrame_ == frame_) return;
    FlushDraws();
    if (pathOn_) TracePath(target);
    graph::Candidate candidates[kMaxTargets * 2]{};
    uint32_t count = 0;
    for (const Target& item : tracking_.depth)
        if (item.texture && item.frameDraws)
            candidates[count++] = {reinterpret_cast<uintptr_t>(item.texture.Get()), item.key, false, item.PickDraws(), 0};
    const engine_motion::Family family = gMotionFamily.load(std::memory_order_acquire);
    for (const Target& item : tracking_.velocity)
        if (item.texture && item.frameDraws && !engine_motion::NeverVelocity(family, item.format))
            candidates[count++] = {reinterpret_cast<uintptr_t>(item.texture.Get()), item.key, true, item.frameDraws, item.rank};
    const auto previous = graph_.Layout();
    graph_.Finish(reinterpret_cast<uintptr_t>(target), candidates, count, frame_);
    tracedFrame_ = frame_;
    if ((previous != graph_.Layout() && pickLogs_ < kMaxPickLogs) || frame_ % 600 == 1)
        LogLine(L"scene graph D3D11: visited=%u temporal=%u others=%u partial=%u over=%u incomplete=%d why=%hs depth=%llu of %u "
            L"motion=%llu layout=%llx", graph_.last.visited, graph_.last.temporal, graph_.last.others, graph_.last.partial, drawnOver_,
            int(graph_.last.incomplete), *graph_.lastWhy ? graph_.lastWhy : "-",
            static_cast<unsigned long long>(tracking_.mainDepth >= 0 ? tracking_.depth[tracking_.mainDepth].key : 0), graph_.last.leadingCount,
            static_cast<unsigned long long>(graph_.Motion()), static_cast<unsigned long long>(graph_.Layout()));
    // A picture shown that leads nowhere near the scene drawn this frame: what replaced it last.
    if (graph_.last.visited <= 2 && tracking_.mainVelocity >= 0 && tracking_.velocity[tracking_.mainVelocity].frameDraws && shortTraces_ < 4)
        for (uint32_t back = 1; back <= std::size(replaced_) && back <= replacedNext_; ++back) {
            const Replaced& last = replaced_[(replacedNext_ - back) % std::size(replaced_)];
            if (last.target != reinterpret_cast<uintptr_t>(target)) continue;
            ++shortTraces_;
            LogLine(L"scene graph D3D11: the picture shown was replaced last by a draw that reads %u texture(s), the first %ux%u format %u, "
                L"and leads back through %u pass(es)", last.reads, last.width, last.height, unsigned(last.format), graph_.last.visited);
            break;
        }
    replacedNext_ = drawnOver_ = 0;
}

// A full-screen-shaped draw on the observed context while SetGameEffects watches: whether it is the game's motion blur
// or temporal anti-aliasing (live_policy::JudgeEffect). When that one is to be left out, the picture it reads is
// copied to what it would write and the draw does not run. True: left out.
// The first full-screen draws that read the scene's vectors, or an image made from them, each on a line: every texture
// it reads (width x height / DXGI format / v = the vectors, m = made from them this frame, d = drawn into this frame,
// b = drawn into by the previous frame) and writes, and what JudgeEffect made of it. An engine whose motion blur or
// anti-aliasing is never found (Unreal Engine 4 in STAR WARS Jedi: Fallen Order: game_blur=0/0 game_taa=0/0) shows
// here which rule its passes miss; one that never reads the vectors in a full-screen draw does it in compute.
void State::TraceEffect(const live_policy::EffectRead* reads, uint32_t readCount, const live_policy::EffectWrite* writes,
    uint32_t writeCount, const live_policy::EffectVerdict& verdict, bool plain, uint32_t sceneWidth, uint32_t sceneHeight,
    bool compute) noexcept
{
    constexpr uint32_t kMaxTraces = 32;
    uint32_t& traces = compute ? computeTraces_ : effectTraces_;
    if (traces >= kMaxTraces) return;
    ++traces;
    char line[480]{};
    size_t used = 0;
    const auto add = [&](const char* format, auto... values) {
        if (used + 1 >= sizeof(line)) return;
        const int wrote = snprintf(line + used, sizeof(line) - used, format, values...);
        if (wrote > 0) used = (std::min)(sizeof(line) - 1, used + size_t(wrote));
    };
    add("reads");
    for (uint32_t index = 0; index < readCount; ++index)
    {
        const live_policy::EffectRead& read = reads[index];
        add(" %ux%u/%u/%s%s%s%s", read.width, read.height, unsigned(read.format), read.vectors ? "v" : "", read.made ? "m" : "",
            read.drawn ? "d" : "", read.drawnBefore ? "b" : "");
    }
    add(" | writes");
    for (uint32_t index = 0; index < writeCount; ++index)
        add(" %ux%u/%u", writes[index].width, writes[index].height, unsigned(writes[index].format));
    LogLine(L"game %ls trace %u frame=%llu scene=%ux%u: %hs | judged %hs pictures=%u histories=%u makes=%d plain=%d",
        compute ? L"compute" : L"effect", traces, static_cast<unsigned long long>(frame_), sceneWidth, sceneHeight, line,
        live_policy::GameEffectName(verdict.effect), verdict.pictures, verdict.histories, verdict.makesFromVectors, plain);
}

// The textures `views` name (a pass's shader inputs), each once, as effect reads, and whether a copy can take each one
// (mip 0 of a texture of one slice and one sample). Releases every view it is given.
uint32_t State::CollectReads(ID3D11ShaderResourceView* const* views, uint32_t viewCount, const Target* vectors,
    live_policy::EffectRead* reads, ComPtr<ID3D11Resource>* readTextures, bool* readWhole) noexcept
{
    uint32_t readCount = 0;
    for (uint32_t slot = 0; slot < viewCount; ++slot)
    {
        ID3D11ShaderResourceView* const view = views[slot];
        if (!view) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
        view->GetDesc(&viewDesc);
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        view->Release();
        ComPtr<ID3D11Texture2D> texture;
        if (viewDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || !resource || FAILED(resource.As(&texture)) || !texture)
            continue;
        bool listed = false;
        for (uint32_t index = 0; index < readCount; ++index) listed = listed || readTextures[index].Get() == resource.Get();
        if (listed) continue;
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        const UINT mip = viewDesc.Texture2D.MostDetailedMip;
        live_policy::EffectRead& read = reads[readCount];
        read = live_policy::EffectRead{};
        read.id = reinterpret_cast<uintptr_t>(resource.Get());
        read.width = mip < 16 ? (std::max)(1u, desc.Width >> mip) : 1u;
        read.height = mip < 16 ? (std::max)(1u, desc.Height >> mip) : 1u;
        read.format = desc.Format;
        read.vectors = vectors && vectors->texture && resource.Get() == vectors->texture.Get();
        read.made = HasTexture(effects_.made, effects_.madeCount, resource.Get());
        read.order = TextureOrder(effects_.drawn, effects_.drawnCount, resource.Get());
        read.drawn = read.order != 0;
        read.drawnBefore = HasTexture(effects_.before, effects_.beforeCount, resource.Get());
        readWhole[readCount] = mip == 0 && desc.ArraySize == 1 && desc.SampleDesc.Count == 1;
        readTextures[readCount++] = resource;
    }
    return readCount;
}


// A tag lives exactly as long as its shader. An address-only cache would
// survive device resets and recycled compute shader objects.
constexpr GUID kThreadsGuid{0x251ffcbe,0x6053,0x45ab,{0x81,0xfd,0x83,0x03,0x9f,0xfb,0xfb,0x3b}};
shader_threads::Group CurrentThreads(ID3D11DeviceContext* context) noexcept
{
    ComPtr<ID3D11ComputeShader> shader;
    context->CSGetShader(&shader, nullptr, nullptr);
    shader_threads::Group group{};
    UINT size = sizeof(group);
    if (!shader || FAILED(shader->GetPrivateData(kThreadsGuid,&size,&group)) || size != sizeof(group)) return {};
    return group.Valid() ? group : shader_threads::kInvalid;
}

// A fullscreen pixel pass with any extra writes must retain the game's original draw.
// A replacement cannot be allowed to skip side effects in higher UAV slots,
// predicates, or a stream-output buffer. Check only after learning the pass.
bool PlainDispatch(ID3D11DeviceContext* context, bool compute) noexcept
{
    ComPtr<ID3D11Predicate> predicate;
    BOOL value = FALSE;
    context->GetPredication(&predicate, &value);
    if (predicate) return false;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return false;
    constexpr UINT low = D3D11_PS_CS_UAV_REGISTER_COUNT;
    constexpr UINT high = D3D11_1_UAV_SLOT_COUNT;
    const UINT limit = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? high : low;
    ID3D11UnorderedAccessView* uavs[high]{};
    if (!compute) context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, limit, uavs);
    else if (limit > low) context->CSGetUnorderedAccessViews(low, limit - low, uavs);
    bool clean = true;
    for (auto* uav : uavs) if (uav) { clean = false; uav->Release(); }
    if (!compute) {
        ID3D11Buffer* streams[D3D11_SO_BUFFER_SLOT_COUNT]{};
        context->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, streams);
        for (auto* buffer : streams) if (buffer) { clean = false; buffer->Release(); }
    }
    return clean;
}

bool PlainPixelTarget(ID3D11DeviceContext* context, uint32_t width, uint32_t height, bool fullscreen, bool urp) noexcept
{
    D3D11_VIEWPORT view{};
    UINT count = 1;
    context->RSGetViewports(&count, &view);
    if (count != 1 || view.TopLeftX != 0 || view.TopLeftY != 0 || view.Width != float(width) || view.Height != float(height))
        return false;
    ComPtr<ID3D11RasterizerState> raster;
    context->RSGetState(&raster);
    if (raster) {
        D3D11_RASTERIZER_DESC desc{};
        raster->GetDesc(&desc);
        if (desc.FillMode != D3D11_FILL_SOLID) return false;
        if (desc.ScissorEnable) {
            D3D11_RECT rect{};
            UINT n = 1;
            context->RSGetScissorRects(&n, &rect);
            if (!fullscreen || n != 1 || (urp
                    ? rect.left > 0 || rect.top > 0 || rect.right < LONG(width) || rect.bottom < LONG(height)
                    : rect.left || rect.top || rect.right != LONG(width) || rect.bottom != LONG(height)))
                return false;
        }
    }
    ComPtr<ID3D11BlendState> blend;
    UINT mask = 0;
    context->OMGetBlendState(&blend, nullptr, &mask);
    if (!(mask & 1u)) return false;
    if (blend) {
        D3D11_BLEND_DESC desc{};
        blend->GetDesc(&desc);
        const auto& rt = desc.RenderTarget[0];
        if (desc.AlphaToCoverageEnable) return false;
        if (!urp) {
            if (rt.BlendEnable || rt.RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL) return false;
        } else {
            // URP can express an opaque blit as Blend One Zero or ColorMask RGB.
            // The original draw still runs and retains its own alpha write mask.
            if ((rt.RenderTargetWriteMask & 7u) != 7u) return false;
            if (rt.BlendEnable) {
                if (rt.SrcBlend != D3D11_BLEND_ONE || rt.DestBlend != D3D11_BLEND_ZERO || rt.BlendOp != D3D11_BLEND_OP_ADD)
                    return false;
                if ((rt.RenderTargetWriteMask & D3D11_COLOR_WRITE_ENABLE_ALPHA) && (rt.SrcBlendAlpha != D3D11_BLEND_ONE
                    || rt.DestBlendAlpha != D3D11_BLEND_ZERO || rt.BlendOpAlpha != D3D11_BLEND_OP_ADD)) return false;
            }
            ComPtr<ID3D11BlendState1> extended;
            if (SUCCEEDED(blend.As(&extended))) {
                D3D11_BLEND_DESC1 full{};
                extended->GetDesc1(&full);
                if (full.RenderTarget[0].LogicOpEnable) return false;
            }
        }
    }
    ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(0, nullptr, &depth);
    if (depth) {
        ComPtr<ID3D11DepthStencilState> state;
        context->OMGetDepthStencilState(&state, nullptr);
        if (!fullscreen || !state) return false;
        D3D11_DEPTH_STENCIL_DESC desc{};
        state->GetDesc(&desc);
        if (desc.StencilEnable || (desc.DepthEnable && (desc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO
            || desc.DepthFunc != D3D11_COMPARISON_ALWAYS))) return false;
    }
    return PlainDispatch(context, false);
}

// gameprofile.4: why a direct pass cannot be replaced by a whole image, or null. It has to cover the scene's part from the
// top left corner, and to write what it draws as it is.
const char* DirectPassRefusal(ID3D11DeviceContext* context, int target, const live_policy::SceneRegion& region) noexcept
{
    D3D11_VIEWPORT view{};
    UINT count = 1;
    context->RSGetViewports(&count, &view);
    // The engine rounds its part and its viewport on their own.
    if (!count || view.TopLeftX != 0.0f || view.TopLeftY != 0.0f || std::fabs(view.Width - float(region.width)) > 2.0f
        || std::fabs(view.Height - float(region.height)) > 2.0f || region.x || region.y) return "viewport";
    ComPtr<ID3D11RasterizerState> raster;
    context->RSGetState(&raster);
    if (raster) {
        D3D11_RASTERIZER_DESC desc{};
        raster->GetDesc(&desc);
        if (desc.FillMode != D3D11_FILL_SOLID) return "fill";
        if (desc.ScissorEnable) {
            D3D11_RECT rect{};
            UINT rects = 1;
            context->RSGetScissorRects(&rects, &rect);
            if (!rects || rect.left > 0 || rect.top > 0 || float(rect.right) < view.Width - 2.0f || float(rect.bottom) < view.Height - 2.0f)
                return "scissor";
        }
    }
    ComPtr<ID3D11BlendState> blend;
    UINT mask = 0;
    context->OMGetBlendState(&blend, nullptr, &mask);
    if (!(mask & 1u)) return "sample_mask";
    if (blend) {
        D3D11_BLEND_DESC desc{};
        blend->GetDesc(&desc);
        const auto& own = desc.RenderTarget[desc.IndependentBlendEnable ? target : 0];
        if (own.BlendEnable || (own.RenderTargetWriteMask & 7u) != 7u) return "blend";
    }
    return nullptr;
}

bool State::GameEffectDraw(uint32_t asked, TaaPending* pending) noexcept
{
    Tracking& t = tracking_;
    if (redirect_.open || swapping_ || t.mainVelocity < 0) return false;
    const Target& vectors = t.velocity[t.mainVelocity];
    if (!vectors.texture) return false;
    FlushDraws();   // what the draws so far went to is drawn into this frame

    ID3D11ShaderResourceView* views[kEffectReads]{};
    immediate_->PSGetShaderResources(0, kEffectReads, views);
    ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    immediate_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, nullptr);

    // What it reads, each texture once (CollectReads lets go of the views).
    live_policy::EffectRead reads[kEffectReads];
    ComPtr<ID3D11Resource> readTextures[kEffectReads];
    bool readWhole[kEffectReads]{};
    const uint32_t readCount = CollectReads(views, kEffectReads, &vectors, reads, readTextures, readWhole);
    // What it writes. A target that is no plain 2D view makes it no effect of the game's.
    live_policy::EffectWrite writes[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ComPtr<ID3D11Resource> writeTextures[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    bool writeWhole[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    uint32_t writeCount = 0;
    bool plain = true;
    for (ID3D11RenderTargetView* view : targets)
    {
        if (!view) continue;
        D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
        view->GetDesc(&viewDesc);
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        view->Release();
        ComPtr<ID3D11Texture2D> texture;
        if (viewDesc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || !resource || FAILED(resource.As(&texture)) || !texture)
        {
            plain = false;
            continue;
        }
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        const UINT mip = viewDesc.Texture2D.MipSlice;
        live_policy::EffectWrite& write = writes[writeCount];
        write.id = reinterpret_cast<uintptr_t>(resource.Get());
        write.width = mip < 16 ? (std::max)(1u, desc.Width >> mip) : 1u;
        write.height = mip < 16 ? (std::max)(1u, desc.Height >> mip) : 1u;
        write.format = desc.Format;
        writeWhole[writeCount] = mip == 0 && desc.ArraySize == 1 && desc.SampleDesc.Count == 1;
        writeTextures[writeCount++] = resource;
    }

    const bool verified = RecordPass(false, reads, readCount, writes, writeCount);
    if (!t.frameOpen) return false;
    const bool traced = gRequireTrace.load(std::memory_order_acquire);
    live_policy::EffectVerdict verdict = live_policy::JudgePixelEffect(reads, readCount, writes, writeCount,
        vectors.width, vectors.height, traced);
    // gameprofile.4: an anti-aliasing pass that draws the screen itself.
    int direct = -1;
    if (traced && verdict.effect == live_policy::GameEffect::eNone && writeCount == 2 && presented_) {
        const int at = writes[0].id == presented_ ? 0 : writes[1].id == presented_ ? 1 : -1;
        const auto own = live_policy::JudgeDirectEffect(reads, readCount, writes, writeCount, at, vectors.width, vectors.height);
        if (own.effect == live_policy::GameEffect::eTemporalAa) {
            verdict = own;
            direct = at;
        }
    }
    ++fullscreenJudged_;
    bool touchesVectors = false;
    for (uint32_t index = 0; index < readCount; ++index) touchesVectors = touchesVectors || reads[index].vectors || reads[index].made;
    if (touchesVectors)
    {
        ++fullscreenVectors_;
        TraceEffect(reads, readCount, writes, writeCount, verdict, plain, vectors.width, vectors.height, false);
    }
    if (verdict.makesFromVectors)
        for (uint32_t index = 0; index < writeCount; ++index)
            AddTexture(effects_.made, effects_.madeCount, kEffectMade, writeTextures[index].Get());
    if (!plain) verdict.effect = live_policy::GameEffect::eNone;
    if (verdict.effect == live_policy::GameEffect::eNone) return false;
    if (direct >= 0) {
        const auto& shown = reads[verdict.picture];
        const char* const why = DirectPassRefusal(immediate_.Get(), direct, FrameRegion(shown.width, shown.height));
        if (why) {
            taaSeenFrame_ = frame_;
            if (directKept_ != why) {
                directKept_ = why;
                LogLine(L"the game's anti-aliasing draws the screen itself, and is left to the game (%hs)", why);
            }
            return false;
        }
    } else if (verdict.effect == live_policy::GameEffect::eTemporalAa && traced) {
        if (!verified || writeCount != 1 || !PlainPixelTarget(immediate_.Get(), writes[0].width, writes[0].height)) {
            taaSeenFrame_ = frame_;
            return false;
        }
    } else {
        // The Unreal pixel path normally just copies the input and upscales at
        // present. For a typed HDR conversion only the event can supply the
        // game's output. Require a whole, single, side-effect-free target.
        if (verdict.effect != live_policy::GameEffect::eTemporalAa || writeCount != 1 || !targets[0]
            || !gSeparateTaaOutput.load(std::memory_order_acquire)
            || !SeparateTaaOutput(reads[verdict.picture].format, writes[0].format)
            || !PlainPixelTarget(immediate_.Get(), writes[0].width, writes[0].height, true))
            pending = nullptr;
    }
    return ApplyEffect(verdict, asked, reads, readCount, readTextures, readWhole, writes, writeCount, writeTextures, writeWhole,
        nullptr, nullptr, 0, 0, pending, {}, direct);
}

// A compute pass about to run while SetGameEffects watches (Dispatch, DispatchIndirect; alpha.25). What it writes
// through unordered-access views is drawn into this frame, as a draw's targets are, so a history it writes is the next
// frame's history; and it is judged as the game's temporal anti-aliasing (live_policy::JudgeComputeEffect: Unreal Engine
// 4 runs its pass in compute, STAR WARS Jedi: Fallen Order). True: it took the pass's place - ran it (`run`, the game's
// own call) and copied the picture it reads over its outputs of the scene's size.
bool State::GameEffectDispatch(uint32_t asked, RunPass run, void* call, uint32_t groupsX, uint32_t groupsY,
    TaaPending* pending) noexcept
{
    Tracking& t = tracking_;
    if (redirect_.open || swapping_) return false;
    FlushDraws();
    ID3D11UnorderedAccessView* outputs[kComputeWrites]{};
    immediate_->CSGetUnorderedAccessViews(0, kComputeWrites, outputs);
    live_policy::EffectWrite writes[kComputeWrites];
    ComPtr<ID3D11Resource> writeTextures[kComputeWrites];
    bool writeWhole[kComputeWrites]{};
    uint32_t writeCount = 0;
    bool plain = true;   // every output a plain 2D view of a texture
    for (ID3D11UnorderedAccessView* view : outputs)
    {
        if (!view) continue;
        D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
        view->GetDesc(&viewDesc);
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        view->Release();
        ComPtr<ID3D11Texture2D> texture;
        if (viewDesc.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D || !resource || FAILED(resource.As(&texture)) || !texture)
        {
            plain = false;
            continue;
        }
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        const UINT mip = viewDesc.Texture2D.MipSlice;
        live_policy::EffectWrite& write = writes[writeCount];
        write.id = reinterpret_cast<uintptr_t>(resource.Get());
        write.width = mip < 16 ? (std::max)(1u, desc.Width >> mip) : 1u;
        write.height = mip < 16 ? (std::max)(1u, desc.Height >> mip) : 1u;
        write.format = desc.Format;
        writeWhole[writeCount] = mip == 0 && desc.ArraySize == 1 && desc.SampleDesc.Count == 1;
        writeTextures[writeCount++] = resource;
    }

    bool leftOut = false;
    if (writeCount && t.mainVelocity >= 0 && t.velocity[t.mainVelocity].texture)
    {
        const Target& vectors = t.velocity[t.mainVelocity];
        ID3D11ShaderResourceView* views[kEffectReads]{};
        immediate_->CSGetShaderResources(0, kEffectReads, views);
        live_policy::EffectRead reads[kEffectReads];
        ComPtr<ID3D11Resource> readTextures[kEffectReads];
        bool readWhole[kEffectReads]{};
        const uint32_t readCount = CollectReads(views, kEffectReads, &vectors, reads, readTextures, readWhole);
        const bool verified = RecordPass(true, reads, readCount, writes, writeCount);
        if (!t.frameOpen) return false;
        live_policy::EffectVerdict verdict =
            live_policy::JudgeComputeEffect(reads, readCount, writes, writeCount, vectors.width, vectors.height);
        const auto threads = verdict.effect == live_policy::GameEffect::eTemporalAa
            ? CurrentThreads(immediate_.Get()) : shader_threads::Group{};
        // One anti-aliasing pass a frame, the first (alpha.26): Unreal leaves the pass's inputs bound, so compute passes
        // after it in the frame read its history and the frame's picture too (Fallen Order: two more a frame).
        if (verdict.effect == live_policy::GameEffect::eTemporalAa)
        {
            if (gRequireTrace.load(std::memory_order_acquire)
            && (!verified || verdict.pictures != 1 || writeCount != 1 || !plain
                || !live_policy::CoversImage(groupsX, groupsY, writes[0].width, writes[0].height, threads)
                || !PlainDispatch(immediate_.Get(), true))) {
                taaSeenFrame_ = frame_;
                verdict.effect = live_policy::GameEffect::eNone;
            } else if (computeTaaFrame_ == frame_) verdict.effect = live_policy::GameEffect::eNone;
            else computeTaaFrame_ = frame_;
        }
        ++computeJudged_;
        bool touchesVectors = false;
        for (uint32_t index = 0; index < readCount; ++index) touchesVectors = touchesVectors || reads[index].vectors || reads[index].made;
        // A scene of another size (Unreal's screen percentage changed) is traced again (alpha.31).
        if (vectors.width != computeTraceWidth_ || vectors.height != computeTraceHeight_)
        {
            computeTraceWidth_ = vectors.width;
            computeTraceHeight_ = vectors.height;
            computeTraces_ = 0;
        }
        if (touchesVectors)
        {
            ++computeVectors_;
            TraceEffect(reads, readCount, writes, writeCount, verdict, plain, vectors.width, vectors.height, true);
        }
        if (!plain) verdict.effect = live_policy::GameEffect::eNone;
        if (verdict.effect != live_policy::GameEffect::eNone)
            leftOut = ApplyEffect(verdict, asked, reads, readCount, readTextures, readWhole, writes, writeCount, writeTextures,
                writeWhole, run, call, groupsX, groupsY, pending, threads);
    }
    // What it writes is drawn into this frame.
    for (uint32_t index = 0; index < writeCount; ++index)
        TouchTexture(effects_.drawn, effects_.drawnCount, kEffectTextures, writeTextures[index].Get());
    return leftOut;
}

// A pass judged to be the game's motion blur or temporal anti-aliasing: counted, and left out when asked (its picture
// copied to its targets or outputs) - the anti-aliasing only once the camera offset this frame was drawn with is known
// from its constants (DLSS takes its place with it). A compute pass (`run`: the game's call) is not skipped: it runs
// and the picture is copied over every output of its that takes it, so an output only it writes (Unreal's half-size
// copy for bloom) stays right. Each outcome logged once with what the pass reads.
bool State::ApplyEffect(live_policy::EffectVerdict verdict, uint32_t asked, const live_policy::EffectRead* reads,
    uint32_t readCount, const ComPtr<ID3D11Resource>* readTextures, const bool* readWhole, const live_policy::EffectWrite* writes,
    uint32_t writeCount, const ComPtr<ID3D11Resource>* writeTextures, const bool* writeWhole, RunPass run, void* call,
    uint32_t groupsX, uint32_t groupsY, TaaPending* pending, shader_threads::Group threads, int direct) noexcept
{
    const bool compute = run != nullptr;
    const uint32_t kind = uint32_t(verdict.effect);
    ++effectSeen_[kind];
    const bool blur = verdict.effect == live_policy::GameEffect::eMotionBlur;
    if (!blur) taaSeenFrame_ = frame_;
    // A generic draw or dispatch is offered only after repeated, unambiguous links to the displayed image.
    const bool eventAsked = !blur && pending && gTaaEvent.load(std::memory_order_acquire)
        && gTaaHandler.load(std::memory_order_acquire) != nullptr;
    const bool askedHere = (asked & (blur ? kEffectsBlur : kEffectsTaa)) != 0
        && (blur || !gRequireTrace.load(std::memory_order_acquire));
    bool ask = askedHere || eventAsked;
    // The anti-aliasing pass: its constants every frame, and it is left out only with the camera offset this frame was
    // drawn with known (DLSS takes its place with it); until then it stays. The game's view buffer gives this frame's
    // own (ue4view.1, ReadView); without it the finder's, the one a period earlier (PredictGameJitter).
    float jitterX = 0.0f, jitterY = 0.0f;
    bool waiting = false;
    if (!blur)
    {
        TakeConstants(compute);
        const live_policy::EffectRead& seen = reads[verdict.picture];
        const live_policy::SceneRegion viewRegion = FrameRegion(seen.width, seen.height);
        const bool viewed = ReadView(compute, viewRegion.width, viewRegion.height);
        float foundX = 0.0f, foundY = 0.0f;
        const bool predicted = PredictGameJitter(foundX, foundY);
        // gamecam.1: the game's camera at this frame's depth draws, where neither told the offset.
        float cameraX = 0.0f, cameraY = 0.0f;
        const bool cameraJittered = !viewed && !predicted && CameraJitter(cameraX, cameraY);
        // gameprofile.4: or the engine's own value, read where it keeps it: clip units, +Y up, of the scene's size here.
        // The feed takes a generic engine's offset the other way round (GameJitterFor).
        float clipX = 0.0f, clipY = 0.0f;
        const CameraOffset offset = direct >= 0 ? gCameraOffset.load(std::memory_order_acquire) : nullptr;
        const bool told = offset && offset(writes[direct].width, writes[direct].height, clipX, clipY);
        if (told) {
            jitterX = -clipX * float(viewRegion.width) * 0.5f;
            jitterY = clipY * float(viewRegion.height) * 0.5f;
        } else if (viewed) {
            jitterX = view_.view.pixelsX;
            jitterY = view_.view.pixelsY;
            if (predicted) CompareJitter(foundX, foundY);
        } else if (predicted) {
            jitterX = foundX;
            jitterY = foundY;
        } else if (cameraJittered) {
            jitterX = cameraX;
            jitterY = cameraY;
        }
        if (ask && !told && !viewed && !predicted && !cameraJittered) {
            ask = false;
            waiting = true;
        }
    }
    const live_policy::EffectRead& picture = reads[verdict.picture];
    const auto takes = [&](uint32_t index) {
        return writeWhole[index] && CopyFamily(picture.format, writes[index].format) && writes[index].width == picture.width
            && writes[index].height == picture.height;
    };
    // A draw's first target must take the picture: it is what the pass shows. Any other (a history) takes it too where
    // it can. A compute pass's outputs come in no such order: one of them must take it. A picture the scene fills only
    // part of (Unreal below 100 % screen percentage) is no stand-in for what the pass writes.
    const live_policy::SceneRegion region = FrameRegion(picture.width, picture.height);
    bool anyTakes = false;
    for (uint32_t index = 0; index < writeCount; ++index) anyTakes = anyTakes || takes(index);
    const bool copies = direct < 0 && !region.part && readWhole[verdict.picture] && (compute ? anyTakes : takes(0));
    // taatone.1: a float output of an 8-bit picture takes DLSS's image once what the pass writes there is known. Any
    // engine whose pass is tied to the image shown (Unreal's own route has its formats).
    const bool toned = direct < 0 && eventAsked && gRequireTrace.load(std::memory_order_acquire) && writeCount == 1 && writeWhole[0]
        && readWhole[verdict.picture] && !region.part && live_policy::ToneOutput(picture.format, writes[0].format)
        && writes[0].width == picture.width && writes[0].height == picture.height
        && picture.width >= kToneColumns * kToneEdge && picture.height >= kToneRows * kToneEdge;
    const live_policy::PassTone tone = toned
        ? WatchTone(verdict.picture, reads, readCount, readTextures, readWhole, writes[0]) : live_policy::PassTone::eUnknown;
    const bool toneKnown = tone == live_policy::PassTone::ePlain || tone == live_policy::PassTone::eDecoded;
    // DLSS at the pass: an output the pass writes whole in the picture's family, of the picture's size, or larger and of
    // the scene's shape (alpha.31: Unreal below 100 % renders into targets of the scene's size and upsamples into the
    // output's); a pass that writes more than the scene fills must cover all of its output.
    // gameprofile.4: a direct pass's is the back buffer, whatever its format: the handler draws it.
    int eventOutput = direct >= 0 && eventAsked && readWhole[verdict.picture] && writeWhole[direct] ? direct : -1;
    if (direct < 0 && eventAsked && readWhole[verdict.picture])
        for (uint32_t index = 0; index < writeCount && eventOutput < 0; ++index)
        {
            const bool same = takes(index) && !region.part;
            // indiefix.2: Unreal Engine 5.4 on DirectX 11 upsamples a packed picture into a float image (MISERY).
            const bool larger = writeWhole[index] && (CopyFamily(picture.format, writes[index].format)
                    || (writeCount == 1 && gSeparateTaaScaled.load(std::memory_order_acquire)
                        && SeparateTaaOutput(picture.format, writes[index].format)))
                && live_policy::ShapedLike(writes[index].width, writes[index].height, region.width, region.height)
                && (writes[index].width > region.width || writes[index].height > region.height)
                // Pixel events already passed PlainPixelTarget, including its exact viewport check.
                && (!compute || live_policy::CoversImage(groupsX, groupsY, writes[index].width, writes[index].height, threads));
            // An upscaler can write FP16 from packed HDR without a cross-format
            // copy. Do not offer this for an auxiliary output, partial draw,
            // unknown dispatch coverage or a handler without separate textures.
            const bool separate = writeCount == 1 && writeWhole[index] && !region.part
                && (toneKnown || gSeparateTaaOutput.load(std::memory_order_acquire))
                && (SeparateTaaOutput(picture.format, writes[index].format) || toneKnown)
                && writes[index].width == picture.width && writes[index].height == picture.height
                && (!compute || (live_policy::CoversImage(groupsX, groupsY, writes[index].width, writes[index].height, threads)
                    && PlainDispatch(immediate_.Get(), true)));
            if (same || larger || separate) eventOutput = int(index);
        }
    // Asked for by the event alone, the pass stays where DLSS cannot take its place.
    const bool noPlace = ask && eventOutput < 0 && !askedHere;
    if (noPlace) ask = false;
    bool leftOut = false, event = false;
    if (ask && eventOutput >= 0)
    {
        ComPtr<ID3D11Texture2D> pictureTexture, outputTexture;
        if (SUCCEEDED(readTextures[verdict.picture].As(&pictureTexture)) && pictureTexture
            && SUCCEEDED(writeTextures[eventOutput].As(&outputTexture)) && outputTexture)
        {
            // DLSS replaces the pass (alpha.32): it does not run. Only a pass with outputs DLSS's image does not go over
            // (a reduced copy for the game's bloom) runs first, as the game made it; and one DLSS does not take the
            // place of in the end runs after all (ReplaceDispatch).
            const bool sideOutputs = writeCount > 1;
            if (sideOutputs && run) run(call);
            pending->run = sideOutputs ? nullptr : run;
            pending->call = call;
            pending->picture = pictureTexture;
            pending->output = outputTexture;
            TaaPass& pass = pending->pass;
            pass = TaaPass{};
            pass.picture = pictureTexture.Get();
            pass.width = region.width;
            pass.height = region.height;
            pass.x = region.x;
            pass.y = region.y;
            pass.format = live_policy::TypedColour(picture.format);
            pass.output = outputTexture.Get();
            pass.outputWidth = writes[eventOutput].width;
            pass.outputHeight = writes[eventOutput].height;
            pass.outputFormat = writes[eventOutput].format;
            pass.direct = direct >= 0;
            // The history beside it is not drawn while the pass is replaced. It is still what the next frame's pass reads as
            // one, which is how that pass is known.
            if (direct >= 0)
                for (uint32_t index = 0; index < writeCount; ++index)
                    TouchTexture(effects_.drawn, effects_.drawnCount, kEffectTextures, writeTextures[index].Get());
            pass.decodedOutput = tone == live_policy::PassTone::eDecoded;
            pending->ready = true;
            event = true;
            ++effectLeft_[kind];
            leftOut = true;
            taaLeftOutFrame_ = frame_;
            gameJitterX_ = jitterX;
            gameJitterY_ = jitterY;
            if (!taaLeftLogged_) {
                taaLeftLogged_ = true;
                LogLine(L"game temporal_aa: DLSS takes the place of the %ls pass, scene %ux%u at (%u,%u) to %ux%u, "
                    L"with the game's camera offset, this frame (%.3f, %.3f) pixels as stored",
                    compute ? L"compute" : L"pixel", region.width, region.height, region.x, region.y,
                    pass.outputWidth, pass.outputHeight, double(jitterX), double(jitterY));
            }
        }
    }
    if (!event && ask && copies)
    {
        // The game's compute pass runs only for outputs the picture does not go over (alpha.32): the rest is replaced.
        bool allTake = true;
        for (uint32_t index = 0; index < writeCount; ++index) allTake = allTake && takes(index);
        if (run && !allTake) run(call);
        for (uint32_t index = 0; index < writeCount; ++index)
        {
            if (!takes(index)) continue;
            CopyWhole(writeTextures[index].Get(), readTextures[verdict.picture].Get(), 0);
            TouchTexture(effects_.drawn, effects_.drawnCount, kEffectTextures, writeTextures[index].Get());
        }
        // A draw's first target holds what it would have drawn: the frame's latest colour target, as a draw would leave it.
        if (!compute && boundColour_ && drawnColour_.Get() != boundColour_) drawnColour_ = boundColour_;
        ++effectLeft_[kind];
        leftOut = true;
        if (!blur)
        {
            taaLeftOutFrame_ = frame_;
            gameJitterX_ = jitterX;
            gameJitterY_ = jitterY;
            if (!taaLeftLogged_) {
                taaLeftLogged_ = true;
                LogLine(L"game temporal_aa left out from now on (a %ls pass): DLSS takes its place with the game's camera offset, "
                    L"this frame (%.3f, %.3f) pixels as stored", compute ? L"compute" : L"full-screen", double(jitterX), double(jitterY));
            }
        }
    }
    else if (!event && ask)
        ++effectRefused_[kind];
    // Each outcome once (the first pass found may not be the one left out every frame after it), with what it reads.
    const uint32_t outcome = leftOut ? kEffectLoggedLeft : ask ? kEffectLoggedRefused : noPlace ? kEffectLoggedNoPlace
        : waiting ? kEffectLoggedWaiting : kEffectLoggedKept;
    if (!(effectLogged_[kind] & outcome))
    {
        effectLogged_[kind] |= outcome;
        char from[32]{}, to[32]{};
        FormatText(picture.format, from, sizeof(from));
        FormatText(writes[0].format, to, sizeof(to));
        LogLine(L"game %hs found: a %hs pass reads this frame's picture %ux%u %hs (%u textures read, %u histories, "
            L"vectors read %hs) and writes %u target(s), the first %ux%u %hs: %hs", live_policy::GameEffectName(verdict.effect),
            compute ? "compute" : "full-screen", picture.width, picture.height, from, readCount, verdict.histories,
            blur ? "or through what was made from them" : "directly", writeCount, writes[0].width, writes[0].height, to,
            leftOut ? (event ? "DLSS takes its place (it runs, then DLSS's image goes over its output)"
                : compute ? "replaced (it runs, then the picture it reads is copied over its outputs of the scene's size)"
                : "left out (the picture it reads copied to its targets)")
            : ask ? (region.part ? "KEPT: the scene fills only part of its picture, and DLSS cannot take its place at the pass"
                : compute ? "KEPT: no copy can take its picture to any of its outputs" : "KEPT: no copy can take its picture to its first target")
            : noPlace ? (toned ? "kept until it is known what it writes there"
                : "KEPT: DLSS's image cannot go where it writes (that format or size)")
            : blur ? "kept (GameMotionBlur=1)"
            : waiting ? "kept until its camera offset is found in its constants" : "kept (GameTaa=1, or DLSS not running)");
        // What it reads, so the pass can be told from the game's others (vectors: the picked velocity texture; made:
        // drawn from them this frame; this_frame / last_frame: drawn into by this frame / by the previous one).
        char readList[360]{};
        size_t used = 0;
        for (uint32_t index = 0; index < readCount; ++index)
        {
            char format[32]{};
            FormatText(reads[index].format, format, sizeof(format));
            const int wrote = snprintf(readList + used, sizeof(readList) - used, "%s%ux%u %s%s%s%s%s", index ? ", " : "",
                reads[index].width, reads[index].height, format, reads[index].vectors ? " vectors" : "", reads[index].made ? " made" : "",
                reads[index].drawn ? " this_frame" : "", reads[index].drawnBefore ? " last_frame" : "");
            if (wrote < 0 || size_t(wrote) >= sizeof(readList) - used) break;
            used += size_t(wrote);
        }
        LogLine(L"game %hs (%hs) reads: %hs; writes %u target(s)", live_policy::GameEffectName(verdict.effect),
            leftOut ? "left out" : ask ? "kept, no copy" : waiting ? "waiting" : "kept", readList, writeCount);
    }
    return leftOut;
}

// The game's temporal anti-aliasing pass, every frame it runs: its pixel shader's first constant buffers copied to
// buffers we can read (ReadConstants reads them two frames later or more). Its camera offset is among them
// (live_policy::FindGameJitter); the first 16 frames are logged once as they are.
// taatone.1. The squares of `from` (in its first mip) into a staging texture of theirs, made when it is needed.
void State::CopyTone(ComPtr<ID3D11Texture2D>& to, ID3D11Resource* from, DXGI_FORMAT format, uint32_t width, uint32_t height) noexcept
{
    if (!to)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = kToneColumns * kToneEdge;
        desc.Height = kToneRows * kToneEdge;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &to)) || !to) return;
    }
    // As CopyWhole: a predicated copy may not happen.
    ID3D11Predicate* predicate = nullptr;
    BOOL predicateValue = FALSE;
    immediate_->GetPredication(&predicate, &predicateValue);
    if (predicate) immediate_->SetPredication(nullptr, FALSE);
    for (uint32_t row = 0; row < kToneRows; ++row)
        for (uint32_t column = 0; column < kToneColumns; ++column)
        {
            // The middle of the square's share of the frame.
            const UINT left = (2 * column + 1) * width / (2 * kToneColumns) - kToneEdge / 2;
            const UINT top = (2 * row + 1) * height / (2 * kToneRows) - kToneEdge / 2;
            const D3D11_BOX box{left, top, 0, left + kToneEdge, top + kToneEdge, 1};
            immediate_->CopySubresourceRegion(to.Get(), 0, column * kToneEdge, row * kToneEdge, 0, from, 0, &box);
        }
    if (predicate)
    {
        immediate_->SetPredication(predicate, predicateValue);
        predicate->Release();
    }
}

// The samples the GPU is through with, oldest first; one it is not through with waits for a later frame.
void State::ReadTone() noexcept
{
    static const std::array<float, 256> decode = [] {
        std::array<float, 256> table{};
        for (uint32_t value = 0; value < 256; ++value) table[value] = live_policy::SrgbDecode(float(value) / 255.0f);
        return table;
    }();
    for (;;)
    {
        ToneWatch::Sample* sample = nullptr;
        for (ToneWatch::Sample& entry : tone_.samples)
            if (entry.frame && entry.complete && (!sample || entry.frame < sample->frame)) sample = &entry;
        if (!sample) return;
        D3D11_MAPPED_SUBRESOURCE read{}, wrote{};
        HRESULT hr = immediate_->Map(sample->wrote.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &wrote);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        if (SUCCEEDED(hr))
        {
            // Copied a frame before the other, so done as well.
            hr = immediate_->Map(sample->read.Get(), 0, D3D11_MAP_READ, 0, &read);
            if (SUCCEEDED(hr))
            {
                live_policy::ToneTile tiles[live_policy::kToneTiles];
                for (uint32_t y = 0; y < kToneRows * kToneEdge; ++y)
                {
                    const auto* const stored = static_cast<const uint8_t*>(read.pData) + size_t(y) * read.RowPitch;
                    const auto* const floats = static_cast<const uint8_t*>(wrote.pData) + size_t(y) * wrote.RowPitch;
                    for (uint32_t x = 0; x < kToneColumns * kToneEdge; ++x)
                    {
                        live_policy::ToneTile& tile = tiles[y / kToneEdge * kToneColumns + x / kToneEdge];
                        for (uint32_t channel = 0; channel < 3; ++channel)   // red and blue may be swapped: the mean is the same
                        {
                            const uint8_t value = stored[x * 4 + channel];
                            uint16_t half = 0;
                            std::memcpy(&half, floats + size_t(x) * 8 + channel * 2, sizeof(half));
                            tile.plain += float(value) / 255.0f;
                            tile.decoded += decode[value];
                            tile.written += census_policy::HalfToFloat(half);
                        }
                    }
                }
                constexpr float kShare = 1.0f / float(kToneEdge * kToneEdge * 3);
                for (live_policy::ToneTile& tile : tiles)
                {
                    tile.plain *= kShare;
                    tile.decoded *= kShare;
                    tile.written *= kShare;
                }
                tone_.proof.Add(live_policy::ReadPassTone(tiles, live_policy::kToneTiles));
                immediate_->Unmap(sample->read.Get(), 0);
            }
            immediate_->Unmap(sample->wrote.Get(), 0);
        }
        sample->frame = 0;
        sample->complete = false;
    }
}

// The game's anti-aliasing pass about to run, with a picture and an output live_policy::ToneOutput names: what it is
// known to write there. Until that is settled the pass has to run as the game made it, and each call measures.
live_policy::PassTone State::WatchTone(uint32_t picture, const live_policy::EffectRead* reads, uint32_t readCount,
    const ComPtr<ID3D11Resource>* readTextures, const bool* readWhole, const live_policy::EffectWrite& write) noexcept
{
    ToneWatch& w = tone_;
    const live_policy::EffectRead& seen = reads[picture];
    if (w.from != seen.format || w.to != write.format || w.width != seen.width || w.height != seen.height)
    {
        w = ToneWatch{};
        w.from = seen.format;
        w.to = write.format;
        w.width = seen.width;
        w.height = seen.height;
    }
    if (w.proof.Known()) return w.proof.Tone();
    ReadTone();
    const live_policy::PassTone tone = w.proof.Tone();
    if (tone != w.logged)
    {
        w.logged = tone;
        const live_policy::ToneRead& last = w.proof.Last();
        if (tone != live_policy::PassTone::eUnknown)
            LogLine(L"game temporal_aa output: the picture's values, %hs (format %u into format %u; distance from as stored %.2f, "
                L"from out of sRGB %.2f, 1 being the two apart; %u of %u squares): %hs", live_policy::PassToneName(tone),
                unsigned(w.from), unsigned(w.to), double(last.plain), double(last.decoded), last.tiles, live_policy::kToneTiles,
                w.proof.Known() ? "DLSS's image goes there the same way" : "the game's pass stays");
    }
    if (w.proof.Known())
    {
        for (ToneWatch::Sample& sample : w.samples) sample = ToneWatch::Sample{};
        return tone;
    }
    // The last frame's pass: its image is the history this one reads. Where it is not, that sample tells nothing.
    for (ToneWatch::Sample& sample : w.samples)
    {
        if (!sample.frame || sample.complete || sample.frame == frame_) continue;
        for (uint32_t index = 0; index < readCount && sample.frame + 1 == frame_ && !sample.complete; ++index)
        {
            if (index == picture || !readWhole[index] || reads[index].id != sample.output || reads[index].format != w.to
                || reads[index].width != w.width || reads[index].height != w.height) continue;
            CopyTone(sample.wrote, readTextures[index].Get(), w.to, w.width, w.height);
            sample.complete = sample.wrote != nullptr;
        }
        if (!sample.complete) sample.frame = 0;
    }
    if (frame_ < w.nextFrame) return tone;
    for (ToneWatch::Sample& sample : w.samples)
    {
        if (sample.frame) continue;
        const bool blue = live_policy::CopyGroup(w.from) == DXGI_FORMAT_B8G8R8A8_TYPELESS;
        CopyTone(sample.read, readTextures[picture].Get(), blue ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM, w.width,
            w.height);
        if (!sample.read) break;
        sample.output = write.id;
        sample.frame = frame_;
        w.nextFrame = frame_ + w.proof.FramesToNext();
        break;
    }
    return tone;
}

void State::TakeConstants(bool compute) noexcept
{
    TaaConstants& c = constants_;
    if (c.lastTaken == frame_) return;
    TaaConstants::Pending* vacant = nullptr;
    for (TaaConstants::Pending& pending : c.pending)
        if (!pending.frame) {
            vacant = &pending;
            break;
        }
    if (!vacant) {   // a gap in the history; the finder waits for 64 frames in a row again
        ++c.gaps;
        return;
    }
    ID3D11Buffer* buffers[kDumpSlots]{};
    UINT first[kDumpSlots]{}, counts[kDumpSlots]{};
    // A compute pass's (alpha.25) or a pixel shader's.
    if (compute && immediate1_) immediate1_->CSGetConstantBuffers1(0, kDumpSlots, buffers, first, counts);
    else if (compute) immediate_->CSGetConstantBuffers(0, kDumpSlots, buffers);
    else if (immediate1_) immediate1_->PSGetConstantBuffers1(0, kDumpSlots, buffers, first, counts);
    else immediate_->PSGetConstantBuffers(0, kDumpSlots, buffers);
    for (uint32_t slot = 0; slot < kDumpSlots; ++slot)
    {
        ID3D11Buffer* const buffer = buffers[slot];
        vacant->size[slot] = 0;
        if (!buffer) continue;
        D3D11_BUFFER_DESC desc{};
        buffer->GetDesc(&desc);
        const uint32_t start = first[slot] * 16;
        vacant->bytes[slot] = desc.ByteWidth;
        vacant->offset[slot] = start;
        if (start < desc.ByteWidth && desc.ByteWidth <= kDumpBufferBytes)
        {
            uint32_t window = counts[slot] ? counts[slot] * 16 : desc.ByteWidth - start;
            window = (std::min)(window, desc.ByteWidth - start);
            window = (std::min)(window, uint32_t(kDumpFloats * sizeof(float)));
            ComPtr<ID3D11Buffer>& staging = vacant->staging[slot];
            D3D11_BUFFER_DESC have{};
            if (staging) staging->GetDesc(&have);
            if (!staging || have.ByteWidth != desc.ByteWidth)
            {
                staging.Reset();
                D3D11_BUFFER_DESC stagingDesc{};
                stagingDesc.ByteWidth = desc.ByteWidth;
                stagingDesc.Usage = D3D11_USAGE_STAGING;
                stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(device_->CreateBuffer(&stagingDesc, nullptr, &staging))) staging.Reset();
            }
            if (staging)
            {
                CopyWhole(staging.Get(), buffer, 0);
                vacant->size[slot] = window;
            }
        }
        buffer->Release();
    }
    vacant->frame = frame_;
    c.lastTaken = frame_;
}

// At EndFrame: the copies two frames old or more, oldest first, read into the history, without waiting unless the
// copy is kConstantsWaitAge frames old (so one is always free for the next frame); then the camera offset found,
// checked or lost.
void State::ReadConstants() noexcept
{
    TaaConstants& c = constants_;
    for (;;)
    {
        TaaConstants::Pending* oldest = nullptr;
        for (TaaConstants::Pending& pending : c.pending)
            if (pending.frame && (!oldest || pending.frame < oldest->frame)) oldest = &pending;
        if (!oldest || frame_ - oldest->frame < 2) return;
        TaaConstants::Entry& entry = c.history[oldest->frame % kConstantsHistory];
        entry.frame = 0;   // not in the history until it is read
        for (float& value : entry.values) value = std::numeric_limits<float>::quiet_NaN();
        for (uint32_t slot = 0; slot < kDumpSlots; ++slot)
        {
            if (!oldest->size[slot] || !oldest->staging[slot]) continue;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const bool wait = frame_ - oldest->frame >= kConstantsWaitAge;
            const HRESULT hr = immediate_->Map(oldest->staging[slot].Get(), 0, D3D11_MAP_READ, wait ? 0u : UINT(D3D11_MAP_FLAG_DO_NOT_WAIT),
                &mapped);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;   // the next frame tries again
            if (wait) ++c.waited;
            if (SUCCEEDED(hr) && mapped.pData)
            {
                std::memcpy(entry.values + slot * kDumpFloats, static_cast<const uint8_t*>(mapped.pData) + oldest->offset[slot],
                    oldest->size[slot]);
                immediate_->Unmap(oldest->staging[slot].Get(), 0);
            }
            c.bytes[slot] = oldest->bytes[slot];
            c.offset[slot] = oldest->offset[slot];
        }
        entry.frame = oldest->frame;
        oldest->frame = 0;
        ++c.read;
        if (!c.logged && ConstantsInRow(entry.frame, kDumpFrames)) {
            c.logged = true;
            LogConstants(entry.frame);
        }
        CheckGameJitter(entry);
    }
}

// Whether the history holds the `frames` frames up to `last`, every one of them.
bool State::ConstantsInRow(uint64_t last, uint32_t frames) const noexcept
{
    if (last < frames) return false;
    for (uint64_t frame = last + 1 - frames; frame <= last; ++frame)
        if (constants_.history[frame % kConstantsHistory].frame != frame) return false;
    return true;
}

// A frame's constants in: with the offset known, whether it repeated as foreseen (four misses lose it); without it,
// every eighth frame a search over the last kJitterFrames.
void State::CheckGameJitter(const TaaConstants::Entry& entry) noexcept
{
    TaaConstants& c = constants_;
    const live_policy::GameJitterFind& known = c.jitter;
    if (known.found)
    {
        const TaaConstants::Entry& before = c.history[(entry.frame - known.period) % kConstantsHistory];
        if (entry.frame <= known.period || before.frame != entry.frame - known.period) return;
        // Four misses in a row lose it (alpha.27; they used to add up over the whole session, so lone ones lost it
        // every 15 to 35 seconds in Fallen Order).
        if (live_policy::SameBits(entry.values[known.index], before.values[known.index])
            && live_policy::SameBits(entry.values[known.index + 1], before.values[known.index + 1])) {
            c.misses = 0;
            return;
        }
        if (++c.misses < 4) return;
        LogLine(L"game camera offset lost: it no longer repeats every %u frames (%u misses in a row); the game's temporal_aa "
            L"is kept until it is found again", known.period, c.misses);
        c.jitter = live_policy::GameJitterFind{};
        c.misses = 0;
        c.lostAt = entry.frame;
        ++c.losses;
        return;
    }
    // floor.2: first where it was, over the last few periods only (a change of resolution loses it there).
    if (c.remembered.found && tracking_.mainVelocity >= 0)
    {
        const uint32_t frames = (std::min)(kJitterFrames, (std::max)(16u, 3 * c.remembered.period));
        if (ConstantsInRow(entry.frame, frames))
        {
            const uint64_t from = entry.frame + 1 - frames;
            for (uint32_t row = 0; row < frames; ++row)
                std::memcpy(jitterRows_ + size_t(row) * kConstantFloats, c.history[(from + row) % kConstantsHistory].values,
                    sizeof(float) * kConstantFloats);
            const Target& vectors = tracking_.velocity[tracking_.mainVelocity];
            const live_policy::GameJitterFind again = live_policy::RefindGameJitter(jitterRows_, frames, kConstantFloats,
                c.remembered, vectors.width, vectors.height);
            if (again.found)
            {
                c.jitter = again;
                c.remembered = again;
                c.misses = 0;
                ++c.refinds;
                LogLine(L"game camera offset found again where it was (floats %u-%u, every %u frames, %hs, x %.1f y %.1f pixels per "
                    L"unit at %ux%u), %llu frames after it was lost; DLSS is given it from the next frame on", again.index % kDumpFloats,
                    again.index % kDumpFloats + 1, again.period, again.unit, double(again.scaleX), double(again.scaleY), vectors.width,
                    vectors.height, static_cast<unsigned long long>(c.lostAt && entry.frame > c.lostAt ? entry.frame - c.lostAt : 0));
                return;
            }
        }
    }
    if (entry.frame % 8 || !ConstantsInRow(entry.frame, kJitterFrames)) return;
    const uint64_t first = entry.frame + 1 - kJitterFrames;
    for (uint32_t row = 0; row < kJitterFrames; ++row)
        std::memcpy(jitterRows_ + size_t(row) * kConstantFloats, c.history[(first + row) % kConstantsHistory].values,
            sizeof(float) * kConstantFloats);
    const Tracking& t = tracking_;
    if (t.mainVelocity < 0) return;
    const Target& vectors = t.velocity[t.mainVelocity];
    const live_policy::GameJitterFind find = live_policy::FindGameJitter(jitterRows_, kJitterFrames, kConstantFloats, kDumpFloats,
        vectors.width, vectors.height);
    if (!find.found) {
        const ULONGLONG now = GetTickCount64();
        if (!c.searchLogged || now - c.searchLoggedAt >= 60000) {
            c.searchLogged = true;
            c.searchLoggedAt = now;
            char nearest[160] = "none";
            if (find.nearIndex >= 0)
                snprintf(nearest, sizeof(nearest), "slot %u floats %u-%u every %u frames, reaching %g and %g as stored",
                    uint32_t(find.nearIndex) / kDumpFloats, uint32_t(find.nearIndex) % kDumpFloats,
                    uint32_t(find.nearIndex) % kDumpFloats + 1, find.nearPeriod, double(find.nearX), double(find.nearY));
            LogLine(L"game camera offset not found in its temporal_aa constants yet (%u candidate pairs over %u frames; passed over: "
                L"%u not numbers below 1, %u too steady, %u never repeating, %u outside a pixel in every unit; the first that "
                L"repeats: %hs); the game's temporal_aa is kept meanwhile", find.candidates, kJitterFrames, find.notNumbers,
                find.steady, find.unrepeated, find.outOfPixel, nearest);
        }
        return;
    }
    c.jitter = find;
    c.remembered = find;
    c.misses = 0;
    const uint32_t slot = find.index / kDumpFloats, at = find.index % kDumpFloats;
    LogLine(L"game camera offset found: constant buffer slot %u floats %u-%u (byte %u of the pass's constants), repeats every "
        L"%u frames, stored in %hs (x %.1f, y %.1f pixels per unit), %u candidate pair(s); DLSS is given it from the next frame "
        L"on, and the game's temporal_aa is left out while DLSS runs", slot, at, at + 1, at * 4, find.period, find.unit,
        double(find.scaleX), double(find.scaleY), find.candidates);
}

// This frame's camera offset in pixels of the scene, as the game stores it: the one a whole number of periods earlier
// (the nearest the history holds; a copy that could not be taken leaves a gap). False: none known.
bool State::PredictGameJitter(float& x, float& y) const noexcept
{
    const TaaConstants& c = constants_;
    const live_policy::GameJitterFind& known = c.jitter;
    if (!known.found || !known.period) return false;
    const TaaConstants::Entry* before = nullptr;
    for (uint64_t back = known.period; back < kConstantsHistory && back < frame_ && !before; back += known.period)
    {
        const TaaConstants::Entry& entry = c.history[(frame_ - back) % kConstantsHistory];
        if (entry.frame == frame_ - back) before = &entry;
    }
    if (!before) return false;
    const float storedX = before->values[known.index], storedY = before->values[known.index + 1];
    if (!std::isfinite(storedX) || !std::isfinite(storedY)) return false;
    x = storedX * known.scaleX;
    y = storedY * known.scaleY;
    return std::fabs(x) < 1.0f && std::fabs(y) < 1.0f;
}

// The game's view buffer at this frame's anti-aliasing pass (ue4view.1), once a frame: the pass's constant buffers
// (TakeConstants's slots) looked up in what the Map and Unmap hooks copied since the pass ran the frame before, and
// read as Unreal's view buffer (live_policy::ReadUnrealView) at the scene's `width` x `height`. Their sizes are watched
// from here on (only the view's once its slot is known), so the first pass reads nothing. True: this frame's camera
// offset is in view_.view, with the game's ClipToPrevClip where it was found too.
bool State::ReadView(bool compute, uint32_t width, uint32_t height) noexcept
{
    ViewRead& v = view_;
    if (v.frame == frame_) return v.view.found;
    v.frame = frame_;
    v.view = live_policy::UnrealView{};
    if (!gViewRead.load(std::memory_order_acquire) || !width || !height)
    {
        // Copies made until now are no part of a later frame's look.
        AcquireSRWLockShared(&gViews.lock);
        v.lastWritten = gViews.writes;
        ReleaseSRWLockShared(&gViews.lock);
        return false;
    }
    ID3D11Buffer* buffers[kViewSlots]{};
    UINT first[kViewSlots]{}, counts[kViewSlots]{};
    if (compute && immediate1_) immediate1_->CSGetConstantBuffers1(0, kViewSlots, buffers, first, counts);
    else if (compute) immediate_->CSGetConstantBuffers(0, kViewSlots, buffers);
    else if (immediate1_) immediate1_->PSGetConstantBuffers1(0, kViewSlots, buffers, first, counts);
    else immediate_->PSGetConstantBuffers(0, kViewSlots, buffers);
    bool watch = false;
    for (uint32_t slot = 0; slot < kViewSlots; ++slot)
    {
        uint32_t bytes = 0;
        if (buffers[slot] && (v.slot < 0 || int(slot) == v.slot))
        {
            D3D11_BUFFER_DESC desc{};
            buffers[slot]->GetDesc(&desc);
            if (desc.ByteWidth >= live_policy::kUnrealViewBytes) bytes = desc.ByteWidth;
        }
        gViewSizes[slot].store(bytes, std::memory_order_relaxed);
        watch = watch || bytes != 0;
    }
    // Unity's camera (unityview.1) may be watched as well.
    gViewWatch.store(watch || CameraSizesWatched(), std::memory_order_release);

    int foundSlot = -1;
    uint32_t foundBytes = 0;
    AcquireSRWLockShared(&gViews.lock);
    const uint64_t newest = gViews.writes;
    for (uint32_t slot = 0; slot < kViewSlots && !v.view.found; ++slot)
    {
        if (!buffers[slot] || (v.slot >= 0 && int(slot) != v.slot)) continue;
        const ViewEntry* entry = nullptr;
        for (const ViewEntry& candidate : gViews.entries)
            if (candidate.buffer == buffers[slot]) entry = &candidate;
        if (!entry) {
            ++v.missing;
            continue;
        }
        if (entry->written <= v.lastWritten) {
            ++v.stale;
            continue;
        }
        const uint32_t offset = first[slot] * 4;
        if (offset >= entry->floats) continue;
        const uint32_t floats = entry->floats - offset;
        std::memcpy(viewValues_, entry->values + offset, size_t(floats) * sizeof(float));
        const bool known = int(slot) == v.slot && v.layout.found;
        live_policy::UnrealView reading = live_policy::ReadUnrealView(viewValues_, floats, width, height,
            known ? v.layout : live_policy::UnrealView{});
        // Rows that no longer hold (the game moved to another view buffer layout): searched afresh.
        if (!reading.found && known) {
            reading = live_policy::ReadUnrealView(viewValues_, floats, width, height);
            if (reading.found) ++v.searches;
        }
        if (!reading.found) continue;
        v.view = reading;
        foundSlot = int(slot);
        foundBytes = entry->floats * 4;
    }
    ReleaseSRWLockShared(&gViews.lock);
    v.lastWritten = newest;
    for (ID3D11Buffer* buffer : buffers)
        if (buffer) buffer->Release();

    if (!v.view.found)
    {
        // A known slot that gives nothing for a second's worth of passes: every slot is looked at again.
        if (v.slot >= 0 && ++v.misses >= 60) {
            LogLine(L"unreal view buffer lost at the pass's slot %d after %u passes without it; every slot is watched again",
                v.slot, v.misses);
            v.slot = -1;
            v.layout = live_policy::UnrealView{};
            v.misses = 0;
            ++v.lost;
        }
        const ULONGLONG now = GetTickCount64();
        if (!v.foundLogged && (!v.missLoggedAt || now - v.missLoggedAt >= 60000)) {
            v.missLoggedAt = now ? now : 1;
            LogLine(L"unreal view buffer not found among the anti-aliasing pass's constant buffers yet (copies written since "
                L"the last pass: none usable; slots with an old copy %llu, never copied %llu, copies %llu, mappings dropped "
                L"%llu); the camera offset comes from the finder", static_cast<unsigned long long>(v.stale),
                static_cast<unsigned long long>(v.missing), static_cast<unsigned long long>(newest),
                static_cast<unsigned long long>(gViews.dropped));
        }
        return false;
    }
    v.misses = 0;
    ++v.reads;
    if (v.view.cameraKnown) ++v.cameras;
    const bool moved = foundSlot != v.slot || v.view.projection != v.layout.projection || v.view.jitterRow != v.layout.jitterRow;
    v.slot = foundSlot;
    v.layout = v.view;
    if (moved || !v.foundLogged)
    {
        v.foundLogged = true;
        LogLine(L"unreal view buffer found: the anti-aliasing pass's constant buffer slot %d (%u bytes), ViewToClip at row %d "
            L"(its copy without the offset %ls), TemporalAAJitter at row %d, ClipToPrevClip at row %d; this frame's camera "
            L"offset (%.4f, %.4f) pixels of the scene's %ux%u as stored; DLSS is given the buffer's offset from now on, and "
            L"the fill and the generator its camera", foundSlot, foundBytes, v.view.projection,
            v.view.withoutOffset ? L"after it" : L"not found", v.view.jitterRow, v.view.cameraRow, double(v.view.pixelsX),
            double(v.view.pixelsY), width, height);
    }
    if (v.view.cameraKnown && !v.cameraLogged)
    {
        v.cameraLogged = true;
        const float* const c = v.view.camera;
        LogLine(L"unreal view buffer: the game's ClipToPrevClip, first frame: x' = (%.5f %.5f %.5f %.5f) y' = (%.5f %.5f %.5f "
            L"%.5f) w = (%.5f %.5f %.5f 1)", double(c[0]), double(c[1]), double(c[2]), double(c[3]), double(c[4]), double(c[5]),
            double(c[6]), double(c[7]), double(c[8]), double(c[9]), double(c[10]));
    }
    return true;
}

// The view buffer's offset against the finder's for the same frame, in pixels as stored: the first difference logged.
void State::CompareJitter(float foundX, float foundY) noexcept
{
    ViewRead& v = view_;
    if (std::fabs(foundX - v.view.pixelsX) <= 1e-3f && std::fabs(foundY - v.view.pixelsY) <= 1e-3f) {
        ++v.agree;
        return;
    }
    ++v.differ;
    if (v.differLogged) return;
    v.differLogged = true;
    LogLine(L"unreal view buffer: this frame's camera offset (%.4f, %.4f) differs from the finder's (%.4f, %.4f), pixels as "
        L"stored; the buffer's is given to DLSS (%llu frames agreed before)", double(v.view.pixelsX), double(v.view.pixelsY),
        double(foundX), double(foundY), static_cast<unsigned long long>(v.agree));
}

// unityview.1: the vertex shader's constant buffers bound for a batch of `draws` draws into the scene's depth target,
// looked up in what the Map and Unmap hooks copied, and every camera in them (live_policy::FindSceneCameras) counted
// for this frame with the batch's draws; PickSceneCamera takes the one that drew the most (unity_MatrixVP of the
// scene's passes, over the frame before's camera a motion-vector pass binds as well). Every size bound here is
// watched from the first batch on (up to kCameraSizes), so the first batches read nothing; once a frame's camera is
// picked, the size of the buffer it was in alone (others are neither copied nor read until the camera is lost for
// kCameraSearchFrames frames, when every size is watched again). Unity writes a constant buffer when a draw needs it
// changed: a camera's at its first draw, so the copy made last is the one these draws ran
// with (the next camera binds its own targets first, which books these draws).
void State::ReadSceneCamera(uint32_t draws) noexcept
{
    CameraTally& u = camera_;
    const uint32_t epoch = gCameraEpoch.load(std::memory_order_acquire);
    if (u.epoch != epoch) {
        u = CameraTally{};
        u.epoch = epoch;
        ForgetCameraSizes();   // and which buffers are copied: the search before may have ended with a few, or a share
        u.copiesBefore = ViewCopies();
    }
    const Tracking& t = tracking_;
    if (t.mainDepth < 0) return;
    const Target& depth = t.depth[t.mainDepth];
    if (!depth.width || !depth.height) return;
    if (u.frame != frame_) {
        u.frame = frame_;
        u.seenCount = 0;
    }
    u.lookedFrame = frame_;
    ++u.looks;
    constexpr UINT kSlots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
    ID3D11Buffer* buffers[kSlots]{};
    UINT first[kSlots]{}, counts[kSlots]{};
    if (immediate1_) immediate1_->VSGetConstantBuffers1(0, kSlots, buffers, first, counts);
    else immediate_->VSGetConstantBuffers(0, kSlots, buffers);
    // A camera is 16 floats; Unity's UnityPerFrame is 64 or more.
    uint32_t bytes[kSlots]{};
    for (UINT slot = 0; slot < kSlots; ++slot)
    {
        if (!buffers[slot]) continue;
        D3D11_BUFFER_DESC desc{};
        buffers[slot]->GetDesc(&desc);
        if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || desc.ByteWidth < 64) continue;
        bytes[slot] = desc.ByteWidth;
        if (u.knownBytes) continue;
        bool watched = false;
        for (const std::atomic<uint32_t>& size : gCameraSizes) watched = watched || size.load(std::memory_order_relaxed) == desc.ByteWidth;
        for (std::atomic<uint32_t>& size : gCameraSizes)
            if (!watched && !size.load(std::memory_order_relaxed)) {
                size.store(desc.ByteWidth, std::memory_order_relaxed);
                watched = true;
            }
    }
    if (CameraSizesWatched()) gViewWatch.store(true, std::memory_order_release);

    bool copied = false, found = false;
    uint32_t dumped = 0;
    for (UINT slot = 0; slot < kSlots; ++slot)
    {
        if (!bytes[slot] || (u.knownBytes && bytes[slot] != u.knownBytes)) continue;
        // slowspells.1: a buffer that is not copied any more may have an old copy.
        if (u.owners.Alone() && !u.owners.Has(reinterpret_cast<uintptr_t>(buffers[slot]))) continue;
        uint32_t floats = 0;
        uint64_t written = 0;
        bool searched = false;
        AcquireSRWLockShared(&gViews.lock);
        for (const ViewEntry& candidate : gViews.entries)
        {
            if (candidate.buffer != buffers[slot]) continue;
            if (candidate.written <= u.copiesBefore) break;
            written = candidate.written;
            for (uint32_t index = 0; index < std::size(u.searchedBuffer); ++index)
                searched = searched || (u.searchedBuffer[index] == candidate.buffer && u.searchedWritten[index] == written);
            // A bind with an offset (Direct3D 11.1) reads the buffer from there on.
            const uint32_t offset = first[slot] * 4;
            if ((!searched || u.dumpPending) && offset < candidate.floats) {
                floats = candidate.floats - offset;
                std::memcpy(cameraValues_, candidate.values + offset, size_t(floats) * sizeof(float));
            } else if (!searched) ++u.offsets;
            break;
        }
        ReleaseSRWLockShared(&gViews.lock);
        copied = copied || searched || floats != 0;
        if (!floats) continue;
        // Once a run, after kCameraSearchFrames frames without a camera: what the buffers hold, for the next look.
        if (u.dumpPending && dumped < kCameraDumpBuffers)
        {
            ++dumped;
            const uint32_t shown = (std::min)(floats, kCameraDumpFloats);
            for (uint32_t from = 0; from < shown; from += 16)
            {
                wchar_t line[400]{};
                int length = swprintf_s(line, L"scene camera dump: VS slot %u, %u bytes, copy %llu, floats %u-%u:", slot,
                    bytes[slot], static_cast<unsigned long long>(written), from, (std::min)(from + 16, shown) - 1);
                for (uint32_t at = from; at < from + 16 && at < shown && length > 0 && length < 380; ++at)
                    length += swprintf_s(line + length, std::size(line) - size_t(length), L" %.6g", double(cameraValues_[at]));
                LogLine(L"%ls", line);
            }
        }
        if (searched) continue;
        live_policy::SceneCamera cameras[4];
        const uint32_t count = live_policy::FindSceneCameras(cameraValues_, floats, depth.width, depth.height, cameras,
            uint32_t(std::size(cameras)));
        if (!count) {
            u.searchedBuffer[u.searchedNext] = buffers[slot];
            u.searchedWritten[u.searchedNext] = written;
            u.searchedNext = (u.searchedNext + 1) % uint32_t(std::size(u.searchedBuffer));
            continue;
        }
        found = true;
        // Each counted with this batch's draws, the same camera from another buffer or batch together.
        for (uint32_t which = 0; which < count; ++which)
        {
            bool same = false;
            for (uint32_t index = 0; index < u.seenCount && !same; ++index)
                if (live_policy::SameSceneCamera(u.seen[index].camera, cameras[which])) {
                    u.seen[index].draws += draws;
                    same = true;
                }
            if (!same && u.seenCount < std::size(u.seen)) {
                u.seen[u.seenCount].camera = cameras[which];
                u.seen[u.seenCount].place = first[slot] * 4 + cameras[which].offset;
                u.seen[u.seenCount].draws = draws;
                u.seen[u.seenCount].bytes = bytes[slot];
                u.seen[u.seenCount].buffer = buffers[slot];
                ++u.seenCount;
            }
        }
    }
    if (dumped) {
        u.dumpPending = false;
        ++u.dumps;
    }
    for (ID3D11Buffer* buffer : buffers)
        if (buffer) buffer->Release();
    if (found) ++u.reads;
    else if (copied) ++u.noCamera;
    else ++u.noCopy;
}

// At CaptureFrame: the camera that drew the most of this frame's depth is the frame's, and with the frame before's it
// makes this frame's ClipToPrevClip (camera_.camera, cameraFrame). A frame without one breaks the run: the next has no
// frame before to go from. kCameraSearchFrames frames of looking in a row without one are said (kCameraReports times a
// run, the first kCameraDumps with what the buffers hold), and a camera found before is searched for afresh in every
// size; the search goes on.
void State::PickSceneCamera() noexcept
{
    CameraTally& u = camera_;
    if (u.epoch != gCameraEpoch.load(std::memory_order_acquire) || u.pickedFrame == frame_) return;
    u.pickedFrame = frame_;
    if (u.turns) {
        // The next frame's share of the buffers.
        gCameraTurns.store(frame_ + 1, std::memory_order_relaxed);
        u.copiesBefore = ViewCopies();
    }
    if (u.frame != frame_ || !u.seenCount)
    {
        if (u.lookedFrame != frame_) return;
        if (u.owners.Frame(0)) WatchCameraOwners();
        if (++u.searchFrames < kCameraSearchFrames) return;
        // A camera found before and lost: every size is watched and read again. slowspells.1: an eighth of the buffers a
        // frame, so that a game whose camera is never found does not pay for every write it makes.
        u.knownBytes = 0;
        u.known = live_policy::SceneCamera{};
        u.owners = live_policy::CameraOwners{};
        ForgetCameraSizes();
        u.turns = true;
        u.copiesBefore = ViewCopies();
        if (u.reports >= kCameraReports) {
            u.searchFrames = 0;
            return;
        }
        ++u.reports;
        u.dumpPending = u.dumps < kCameraDumps;
        LogLine(L"scene camera not found among the vertex shader's constant buffers at the scene's depth draws for %u frames "
            L"(batches looked at %llu, without a copy %llu, without a camera %llu, past a bind's offset %llu); the fill keeps "
            L"fitting the camera, the search goes on%ls", u.searchFrames, static_cast<unsigned long long>(u.looks),
            static_cast<unsigned long long>(u.noCopy), static_cast<unsigned long long>(u.noCamera),
            static_cast<unsigned long long>(u.offsets), u.dumpPending ? L", and the next look writes the buffers out" : L"");
        u.searchFrames = 0;
        return;
    }
    u.searchFrames = 0;
    ++u.frames;
    if (u.seenCount > 1) ++u.several;
    // The camera that drew the most; on a tie (two cameras in one buffer are counted with the same draws), the one where
    // the frame before's was found, so that the pick does not move between them from frame to frame (unityview.3).
    const auto knownPlace = [&](const CameraTally::Seen& seen) {
        return u.known.found && seen.camera.offset == u.known.offset && seen.camera.columns == u.known.columns
            && seen.bytes == u.knownBytes;
    };
    const CameraTally::Seen* best = &u.seen[0];
    bool tied = false;
    for (uint32_t index = 1; index < u.seenCount; ++index)
    {
        const CameraTally::Seen& seen = u.seen[index];
        if (seen.draws == best->draws) tied = true;
        if (seen.draws > best->draws || (seen.draws == best->draws && knownPlace(seen) && !knownPlace(*best))) best = &seen;
    }
    if (tied) ++u.ties;
    if (u.known.found && !knownPlace(*best)) ++u.moves;
    // Where the frame's camera was found: said when that changes (a few times a run at most).
    if ((!u.known.found || best->camera.offset != u.known.offset || best->camera.columns != u.known.columns
            || best->bytes != u.knownBytes) && u.foundLogs < kCameraReports * 2 && ++u.foundLogs)
        LogLine(L"scene camera found: the game's camera in a %u-byte vertex-shader constant buffer at float %u (%ls), vertical "
            L"field of view %.2f deg, pixels %.3f of square, jitter taken out (%.4f, %.4f) px of the scene's %ux%u as stored, "
            L"%u draws of %u camera(s) this frame; the fill and the generator get the game's camera", best->bytes,
            best->camera.offset, best->camera.columns ? L"by columns" : L"by rows", live_policy::CameraFovDegrees(best->camera),
            best->camera.pixelShape,
            double(best->camera.jitterX), double(best->camera.jitterY), tracking_.mainDepth >= 0 ? tracking_.depth[tracking_.mainDepth].width : 0u,
            tracking_.mainDepth >= 0 ? tracking_.depth[tracking_.mainDepth].height : 0u, best->draws, u.seenCount);
    // The size the frame's camera was in alone is watched from now on.
    if (best->bytes != u.knownBytes) {
        ForgetCameraSizes();
        gCameraSizes[0].store(best->bytes, std::memory_order_relaxed);
        u.owners = live_policy::CameraOwners{};
    }
    u.turns = false;
    gCameraTurns.store(0, std::memory_order_relaxed);
    u.known = best->camera;
    u.knownBytes = best->bytes;
    if (u.owners.Frame(reinterpret_cast<uintptr_t>(best->buffer))) WatchCameraOwners();
    gCameraPlace.store(best->place, std::memory_order_relaxed);
    if (u.last.found && u.lastFrame + 1 == frame_)
    {
        if (live_policy::CameraClipToPrevClip(u.last, best->camera, u.camera))
        {
            u.cameraFrame = frame_;
            ++u.cameras;
            if (!u.cameraLogged)
            {
                u.cameraLogged = true;
                const float* const c = u.camera;
                LogLine(L"unity camera: ClipToPrevClip, first frame (as the depth is stored): x' = (%.5f %.5f %.5f %.5f) y' = "
                    L"(%.5f %.5f %.5f %.5f) w = (%.5f %.5f %.5f 1)", double(c[0]), double(c[1]), double(c[2]), double(c[3]),
                    double(c[4]), double(c[5]), double(c[6]), double(c[7]), double(c[8]), double(c[9]), double(c[10]));
            }
        }
        else ++u.refused;
    }
    u.last = best->camera;
    u.lastFrame = frame_;
    u.jitter[u.jitterAt % 8][0] = best->camera.jitterX;
    u.jitter[u.jitterAt % 8][1] = best->camera.jitterY;
    ++u.jitterAt;
    if (u.jitterCount < 8) ++u.jitterCount;
}

// slowspells.1: u.owners.Alone() has changed: the buffers the camera is in alone are copied, or every one of its size again,
// and then what was copied before says nothing about a buffer written since.
void State::WatchCameraOwners() noexcept
{
    CameraTally& u = camera_;
    const bool alone = u.owners.Alone();
    for (uint32_t index = 0; index < live_policy::CameraOwners::kMost; ++index)
        gCameraOwners[index].store(reinterpret_cast<const void*>(u.owners.Owner(index)), std::memory_order_relaxed);
    gCameraAlone.store(alone, std::memory_order_release);
    if (!alone) u.copiesBefore = ViewCopies();
    if (u.ownerLogs >= kCameraReports * 2) return;
    ++u.ownerLogs;
    if (alone) LogLine(L"scene camera: found in %u buffer(s) of %u bytes, which alone are copied from here on", u.owners.Count(),
        u.knownBytes);
    else LogLine(L"scene camera: not in the buffers it was in any more after %u frames; every buffer of %u bytes is copied again",
        u.owners.Held(), u.knownBytes);
}

// gamecam.1, at the game's anti-aliasing pass where neither Unreal's view buffer nor the pass's constants told the
// offset: the one this frame's camera was drawn with, read at the depth draws before the pass (the camera that drew the
// most so far), stated as an offset the game stores (the picture moved by the opposite; DLSS is told the picture's own
// move, as with the feed's own jitter). Only for a camera jittered lately: one that never is leaves the pass alone.
bool State::CameraJitter(float& x, float& y) noexcept
{
    CameraTally& u = camera_;
    if (!gCameraRead.load(std::memory_order_acquire) || !gCameraTrusted.load(std::memory_order_acquire)
        || u.epoch != gCameraEpoch.load(std::memory_order_acquire)
        || u.frame != frame_ || !u.seenCount || u.jitterCount < 4)
        return false;
    float lowX = 1.0f, highX = -1.0f, lowY = 1.0f, highY = -1.0f;
    for (uint32_t index = 0; index < u.jitterCount; ++index)
    {
        lowX = (std::min)(lowX, u.jitter[index][0]);
        highX = (std::max)(highX, u.jitter[index][0]);
        lowY = (std::min)(lowY, u.jitter[index][1]);
        highY = (std::max)(highY, u.jitter[index][1]);
    }
    if (!(highX - lowX > 0.02f || highY - lowY > 0.02f)) return false;
    const CameraTally::Seen* best = &u.seen[0];
    for (uint32_t index = 1; index < u.seenCount; ++index)
        if (u.seen[index].draws > best->draws) best = &u.seen[index];
    x = -best->camera.jitterX;
    y = -best->camera.jitterY;
    ++u.taaJitters;
    return true;
}

// The first 16 frames of the pass's constants up to `last`, once: what each buffer holds and what changes.
void State::LogConstants(uint64_t last) const noexcept
{
    const TaaConstants& c = constants_;
    const uint64_t first = last + 1 - kDumpFrames;
    LogLine(L"game temporal_aa constants over %u frames (its camera offset is among the values that change from frame to frame):",
        kDumpFrames);
    wchar_t values[400];
    for (uint32_t slot = 0; slot < kDumpSlots; ++slot)
    {
        if (!c.bytes[slot]) continue;
        // Floats read: the window up to the last that is a number in the first frame.
        const TaaConstants::Entry& head = c.history[first % kConstantsHistory];
        uint32_t floats = 0;
        for (uint32_t index = 0; index < kDumpFloats; ++index)
            if (!std::isnan(head.values[slot * kDumpFloats + index])) floats = index + 1;
        if (!floats)
        {
            LogLine(L"  slot %u: buffer of %u bytes at %u, not read (larger than %u bytes, or its copy was not mapped)", slot,
                c.bytes[slot], c.offset[slot], kDumpBufferBytes);
            continue;
        }
        bool changes[kDumpFloats]{};
        uint32_t changing = 0;
        for (uint32_t index = 0; index < floats; ++index)
        {
            for (uint64_t frame = first + 1; frame <= last && !changes[index]; ++frame)
                changes[index] = !live_policy::SameBits(c.history[frame % kConstantsHistory].values[slot * kDumpFloats + index],
                    head.values[slot * kDumpFloats + index]);
            if (changes[index]) ++changing;
        }
        LogLine(L"  slot %u: buffer of %u bytes, the pass's constants at byte %u, %u floats read, %u change", slot, c.bytes[slot],
            c.offset[slot], floats, changing);
        for (uint32_t at = 0; at < floats && at < kLogFirstFloats; at += 16)
        {
            size_t used = 0;
            values[0] = 0;
            for (uint32_t index = at; index < floats && index < at + 16; ++index)
            {
                const int wrote = swprintf_s(values + used, std::size(values) - used, L" %.6g", double(head.values[slot * kDumpFloats + index]));
                if (wrote > 0) used += size_t(wrote);
            }
            LogLine(L"  slot %u floats %u-%u (first frame):%ls", slot, at, (std::min)(floats, at + 16) - 1, values);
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
                    double(c.history[frame % kConstantsHistory].values[slot * kDumpFloats + index]));
                if (wrote > 0) used += size_t(wrote);
            }
            LogLine(L"  slot %u float %u by frame:%ls", slot, index, values);
        }
    }
}

// The slots of ID3D11DeviceContext and ID3D11DeviceContext1, counted from the declaration order in the Windows SDK's
// d3d11.h and d3d11_1.h (10.0.22621.0 and 10.0.28000.0 agree).
enum Method : int
{
    kPSSetShaderResources = 8, kPSSetSamplers = 10, kDrawIndexed = 12, kDraw = 13, kMap = 14, kUnmap = 15, kDrawIndexedInstanced = 20,
    kDrawInstanced = 21, kOMSetRenderTargets = 33,
    kOMSetRenderTargetsAndUnorderedAccessViews = 34, kDrawAuto = 38, kDrawIndexedInstancedIndirect = 39,
    kDrawInstancedIndirect = 40, kDispatch = 41, kDispatchIndirect = 42, kRSSetViewports = 44, kRSSetScissorRects = 45,
    kCopyRegion = 46, kCopyResource = 47, kClearRenderTargetView = 50, kResolve = 57,
    kClearDepthStencilView = 53, kExecuteCommandList = 58,
    kRSGetViewports = 95, kClearState = 110, kFinishCommandList = 114, kDiscardResource = 117, kDiscardView = 118,
    kSwapDeviceContextState = 131, kDiscardView1 = 133,
};
// The slots a deferred context's calls are noted from (Recorder), in its two tables, and the sampler binds swapped on
// them (mipbias.1): a table that shows another body for any of these is looked at again (Recorder::Shows).
constexpr int kRecordedSlots[] = {
    kDraw, kDrawIndexed, kDrawInstanced, kDrawIndexedInstanced, kDrawAuto, kDrawIndexedInstancedIndirect, kDrawInstancedIndirect,
    kOMSetRenderTargets, kOMSetRenderTargetsAndUnorderedAccessViews, kClearDepthStencilView, kClearRenderTargetView, kExecuteCommandList, kClearState,
    kFinishCommandList, kPSSetSamplers,
};
constexpr int kRecordedSlots1[] = {kDiscardResource, kDiscardView, kDiscardView1};

// ---- deferred contexts: the recording side (d3d11list.1) ----
// Marks our own calls on a context, so the hooks they pass leave them alone.
struct Inside
{
    Inside() noexcept { ++tInside; }
    ~Inside() { --tInside; }
    Inside(const Inside&) = delete;
    Inside& operator=(const Inside&) = delete;
};

// One per deferred context of the attached device: claimed when a hook first sees the context, let go when the context
// is destroyed (ContextWatch). Any thread may compare `context` and `context1`; every other member belongs to the thread
// recording on the context, which Direct3D allows to be one at a time. Never freed (gRecorders).
struct Recorder
{
    std::atomic<const void*> context{nullptr};    // null: free
    std::atomic<const void*> context1{nullptr};   // its ID3D11DeviceContext1, compared like `context`
    uint64_t epoch = 0;                           // the attachment what follows belongs to (gEpoch; 0: none)
    // What the context's output merger holds. Our references: a view the game releases while it is bound stays one.
    ComPtr<ID3D11RenderTargetView> views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ComPtr<ID3D11DepthStencilView> depth;
    UINT count = 0;                               // up to the last colour view that is not null
    bool bindNoted = false;                       // the list's notes already name what is bound
    uint32_t pendingDraws = 0;                    // draws since the last event
    ListNotes* notes = nullptr;                   // the list being recorded (our reference; null: none yet)
    const void* drawnDepth = nullptr;
    const void* drawnVelocity = nullptr;
    // The bodies the context's table showed for the recorded slots at the last look (Shows).
    void* shown[std::size(kRecordedSlots) + std::size(kRecordedSlots1)]{};

    bool Owns(const void* pointer) const noexcept
    {
        return pointer && (context.load(std::memory_order_acquire) == pointer || context1.load(std::memory_order_acquire) == pointer);
    }

    // Everything let go: the list being noted, and the output merger as it was known.
    void Drop() noexcept
    {
        if (notes)
        {
            notes->Release();
            notes = nullptr;
        }
        for (ComPtr<ID3D11RenderTargetView>& view : views) view.Reset();
        depth.Reset();
        count = 0;
        bindNoted = false;
        pendingDraws = 0;
        drawnDepth = drawnVelocity = nullptr;
        epoch = 0;
    }

    // A new attachment, or the context's first look: what was noted before goes, and the output merger is read from the
    // context itself (the rest of a list recorded across the attach is noted from here on).
    void Restart(ID3D11DeviceContext* recorded, uint64_t now) noexcept
    {
        Drop();
        ID3D11RenderTargetView* held[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* heldDepth = nullptr;
        {
            Inside inside;
            recorded->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, held, &heldDepth);
        }
        for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot)
        {
            views[slot].Attach(held[slot]);   // the references OMGetRenderTargets gave
            if (held[slot]) count = slot + 1;
        }
        depth.Attach(heldDepth);
        epoch = now;
    }

    // One event, naming `objects` (the notes take a reference to each). Nothing is kept once the notes overflowed: the
    // list then counts as one that was not seen.
    void Push(NoteKind kind, uint32_t number, float value, const float* area, IUnknown* const* objects, uint32_t objectCount) noexcept
    {
        if (!notes)
        {
            notes = new (std::nothrow) ListNotes();
            if (!notes) return;
            notes->epoch = epoch;
        }
        ListNotes& n = *notes;
        if (n.overflowed) return;
        if (n.events.size() >= kMaxListEvents)
        {
            n.overflowed = true;
            return;
        }
        try
        {
            NoteEvent event;
            event.kind = kind;
            event.count = number;
            event.first = uint32_t(n.objects.size());
            event.value = value;
            if (area) std::memcpy(event.area, area, sizeof(event.area));
            for (uint32_t index = 0; index < objectCount; ++index) n.objects.emplace_back(objects[index]);
            n.events.push_back(event);
        }
        catch (...)
        {
            n.overflowed = true;
        }
    }

    void NoteBind() noexcept
    {
        IUnknown* objects[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1]{};
        for (UINT slot = 0; slot < count; ++slot) objects[slot] = views[slot].Get();
        objects[count] = depth.Get();
        Push(NoteKind::eBind, count, 0.0f, nullptr, objects, count + 1);
        bindNoted = true;
    }

    // The draws since the last event go into the notes, after what they were drawn into where that is not noted yet,
    // with the context's first viewport (it matters for a depth target alone: State::NoteRegion).
    void Flush(ID3D11DeviceContext* recorded) noexcept
    {
        const uint32_t draws = pendingDraws;
        if (!draws) return;
        pendingDraws = 0;
        if (!bindNoted) NoteBind();
        float area[4]{};
        if (depth)
        {
            UINT viewports = 1;
            D3D11_VIEWPORT viewport{};
            {
                Inside inside;
                recorded->RSGetViewports(&viewports, &viewport);
            }
            if (viewports)
            {
                area[0] = viewport.TopLeftX;
                area[1] = viewport.TopLeftY;
                area[2] = viewport.Width;
                area[3] = viewport.Height;
            }
        }
        Push(NoteKind::eDraws, draws, 0.0f, area, nullptr, 0);
        Inside inside;
        if (depth) {
            ComPtr<ID3D11Resource> scene;
            depth->GetResource(&scene);
            if (scene && scene.Get() == gListDepth.load(std::memory_order_acquire)) drawnDepth = scene.Get();
        }
        if (const auto selected = gListVelocity.load(std::memory_order_acquire)) {
            for (UINT i = 0; i < count; ++i) if (views[i]) {
                ComPtr<ID3D11Resource> vectors;
                views[i]->GetResource(&vectors);
                if (vectors.Get() == selected) drawnVelocity = selected;
            }
        }
    }

    // Record on the game's deferred context. Never submit, flush the driver,
    // or publish shared handles here. A dropped list cannot produce a frame.
    ComPtr<ID3D11Texture2D> Save(ID3D11DeviceContext* recorded, ID3D11Resource* resource) noexcept
    {
        if (!resource || !notes || notes->overflowed || notes->saves >= 4 || notes->epoch != epoch) return {};
        if (resource == drawnDepth) drawnDepth = nullptr;
        else if (resource == drawnVelocity) drawnVelocity = nullptr;
        else return {};
        Inside inside;
        ComPtr<ID3D11Predicate> predicate;
        BOOL test = FALSE;
        recorded->GetPredication(&predicate, &test);
        if (predicate) return {};
        ComPtr<ID3D11Texture2D> texture, copy;
        if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))) || !texture) return {};
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (desc.MipLevels != 1 || desc.ArraySize != 1 || desc.MiscFlags || desc.Usage != D3D11_USAGE_DEFAULT
            || !(desc.BindFlags & (D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_RENDER_TARGET))) return {};
        ComPtr<ID3D11Device> device;
        recorded->GetDevice(&device);
        if (!device || device.Get() != gDevice.load(std::memory_order_acquire)) return {};
        const uint64_t estimate = uint64_t(desc.Width) * desc.Height * 8 * desc.SampleDesc.Count;
        if (!estimate || estimate > kListBytes) return {};
        if (gListBytes.fetch_add(estimate, std::memory_order_acq_rel) > kListBytes - estimate
            || FAILED(device->CreateTexture2D(&desc, nullptr, &copy)) || !copy) {
            gListBytes.fetch_sub(estimate, std::memory_order_relaxed);
            return {};
        }
        notes->bytes += estimate;
        ++notes->saves;
        recorded->CopyResource(copy.Get(), texture.Get());
        return copy;
    }

    void Leaving(ID3D11DeviceContext* recorded, UINT nextCount, ID3D11RenderTargetView* const* next) noexcept
    {
        if (!drawnVelocity) return;
        for (UINT i = 0; i < count; ++i) if (views[i]) {
            Inside inside;
            ComPtr<ID3D11Resource> resource;
            views[i]->GetResource(&resource);
            if (resource.Get() != drawnVelocity) continue;
            for (UINT j = 0; j < nextCount; ++j) if (next[j]) {
                ComPtr<ID3D11Resource> retained;
                next[j]->GetResource(&retained);
                if (retained.Get() == drawnVelocity) return;
            }
            const auto copy = Save(recorded, resource.Get());
            if (copy) {
                IUnknown* objects[] = { resource.Get(),copy.Get() };
                Push(NoteKind::eLeaving, 1, 0, nullptr, objects, 2);
            }
            return;
        }
    }

    void Bind(ID3D11DeviceContext* recorded, UINT newCount, ID3D11RenderTargetView* const* newViews, ID3D11DepthStencilView* newDepth) noexcept
    {
        ID3D11RenderTargetView* now[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        UINT nowCount = 0;
        if (newViews)
            for (UINT slot = 0; slot < newCount && slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot)
            {
                now[slot] = newViews[slot];
                if (now[slot]) nowCount = slot + 1;
            }
        // Engines set the same targets again and again.
        bool same = depth.Get() == newDepth && nowCount == count;
        for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && same; ++slot) same = views[slot].Get() == now[slot];
        if (same) return;
        Flush(recorded);
        Leaving(recorded,nowCount,now);
        for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) views[slot] = now[slot];
        depth = newDepth;
        count = nowCount;
        bindNoted = false;
    }

    // ClearState, or a FinishCommandList or ExecuteCommandList that leaves the context's state at its defaults.
    void Unbind(ID3D11DeviceContext* recorded) noexcept
    {
        Flush(recorded);
        for (ComPtr<ID3D11RenderTargetView>& view : views) view.Reset();
        depth.Reset();
        count = 0;
        bindNoted = false;
    }

    void ClearDepth(ID3D11DeviceContext* recorded, ID3D11DepthStencilView* view, float value) noexcept
    {
        Flush(recorded);
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        const auto copy = Save(recorded, resource.Get());
        IUnknown* objects[] = { view,copy.Get() };
        Push(NoteKind::eClearDepth, copy ? 1 : 0, value, nullptr, objects, copy ? 2 : 1);
    }

    void Discard(ID3D11DeviceContext* recorded, ID3D11Resource* resource) noexcept
    {
        if (!resource) return;
        Flush(recorded);
        const auto copy = Save(recorded, resource);
        IUnknown* objects[] = { resource,copy.Get() };
        Push(NoteKind::eDiscard, copy ? 1 : 0, 0.0f, nullptr, objects, copy ? 2 : 1);
    }

    // The context executes a list inside the one it records: the inner list's notes go into these, to be replayed in
    // their place.
    void Executing(ID3D11DeviceContext* recorded, ID3D11CommandList* list) noexcept
    {
        Flush(recorded);
        const ComPtr<ListNotes> inner = NotesOf(list);
        IUnknown* const object = inner.Get();
        Push(NoteKind::eExecute, 0, 0.0f, nullptr, &object, 1);
    }

    // After it: the targets the context had are back (`restore`), or none is bound. The replay's targets are the inner
    // list's last either way, so the next draws are preceded by an eBind.
    void Executed(ID3D11DeviceContext* recorded, BOOL restore) noexcept
    {
        if (!restore) Unbind(recorded);
        bindNoted = false;
    }

    // FinishCommandList made `list` (null: it failed). The notes become the list's; a list with nothing noted gets empty
    // notes all the same, so that a list without any was not seen recording. Without `restore` the context's state goes
    // back to its defaults; with it, the targets carry over into the next list, whose notes start by naming them.
    void Finish(ID3D11DeviceContext* recorded, BOOL restore, ID3D11CommandList* list) noexcept
    {
        Flush(recorded);
        if (list && !notes)
        {
            notes = new (std::nothrow) ListNotes();
            if (notes) notes->epoch = epoch;
        }
        if (list && notes) list->SetPrivateDataInterface(kNotesGuid, notes);   // the list's reference
        if (notes)
        {
            notes->Release();
            notes = nullptr;
        }
        drawnDepth = drawnVelocity = nullptr;
        if (!restore) Unbind(recorded);
        bindNoted = false;
    }

    // The context's table shows other bodies for the recorded slots than at the last look. Fast: a few compares.
    bool Shows(ID3D11DeviceContext* recorded) noexcept
    {
        void** const table = *reinterpret_cast<void***>(recorded);
        const void* const other = context1.load(std::memory_order_acquire);
        void** const table1 = other ? *reinterpret_cast<void** const*>(other) : nullptr;
        bool changed = false;
        size_t at = 0;
        for (const int index : kRecordedSlots)
        {
            changed = changed || shown[at] != table[index];
            shown[at++] = table[index];
        }
        for (const int index : kRecordedSlots1)
        {
            void* const now = table1 ? table1[index] : nullptr;
            changed = changed || shown[at] != now;
            shown[at++] = now;
        }
        return changed;
    }
};

std::atomic<Recorder*> gRecorders{nullptr};   // kMaxRecorders of them, from the first Attach on; never freed
std::atomic<bool> gRecordersFullLogged{false};

// A deferred context's private data: the runtime lets go of it when the context is destroyed, and the context's recorder
// is let go with it.
class ContextWatch final : public IUnknown
{
public:
    explicit ContextWatch(Recorder* recorder) noexcept : recorder_(recorder) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!left)
        {
            // Nobody records on a context being destroyed. Its slot is free once this returns.
            recorder_->Drop();
            recorder_->context1.store(nullptr, std::memory_order_release);
            recorder_->context.store(nullptr, std::memory_order_release);
            delete this;
        }
        return left;
    }

private:
    std::atomic<ULONG> refs_{1};
    Recorder* recorder_;
};

Recorder* FindRecorder(const void* pointer) noexcept
{
    Recorder* const all = gRecorders.load(std::memory_order_acquire);
    if (!all || !pointer) return nullptr;
    for (size_t index = 0; index < kMaxRecorders; ++index)
        if (all[index].Owns(pointer)) return &all[index];
    return nullptr;
}

// The bodies a recorded context's table shows that no hook is on yet get theirs (PlaceShownBodies), under the lock.
void PlaceRecordedBodies(Recorder& recorder, ID3D11DeviceContext* recorded) noexcept
{
    ID3D11DeviceContext1* const recorded1 =
        static_cast<ID3D11DeviceContext1*>(const_cast<void*>(recorder.context1.load(std::memory_order_acquire)));
    Locked lock;
    if (Live()) PlaceShownBodies(recorded, recorded1, true);
}

// The first look at a context: a recorder for it when it is a deferred context of the attached device.
Recorder* ClaimRecorder(ID3D11DeviceContext* context, uint64_t epoch) noexcept
{
    Recorder* const all = gRecorders.load(std::memory_order_acquire);
    if (!all) return nullptr;
    Inside inside;
    if (context->GetType() != D3D11_DEVICE_CONTEXT_DEFERRED) return nullptr;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device || device.Get() != gDevice.load(std::memory_order_acquire)) return nullptr;
    ComPtr<ID3D11DeviceContext1> context1;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context1)))) context1.Reset();
    Recorder* claimed = nullptr;
    for (size_t index = 0; index < kMaxRecorders && !claimed; ++index)
    {
        const void* expected = nullptr;
        if (all[index].context.compare_exchange_strong(expected, context, std::memory_order_acq_rel)) claimed = &all[index];
    }
    if (!claimed)
    {
        if (!gRecordersFullLogged.exchange(true, std::memory_order_relaxed))
            LogLine(L"more than %zu deferred contexts: the lists of the rest are not followed", kMaxRecorders);
        return nullptr;
    }
    claimed->context1.store(context1.Get(), std::memory_order_release);   // compared only; alive while the context is
    // Its watch, whose last release frees the slot: the context's reference is the one that counts. A recorder without
    // a watch could outlive its context, so a context that takes none gets no recorder.
    ContextWatch* const watch = new (std::nothrow) ContextWatch(claimed);
    if (!watch)
    {
        claimed->context1.store(nullptr, std::memory_order_release);
        claimed->context.store(nullptr, std::memory_order_release);
        return nullptr;
    }
    const bool watched = SUCCEEDED(context->SetPrivateDataInterface(kWatchGuid, watch));
    watch->Release();
    if (!watched) return nullptr;
    claimed->Restart(context, epoch);
    claimed->Shows(context);
    PlaceRecordedBodies(*claimed, context);
    return claimed;
}

// What a thread last looked up: most threads record on one context at a time. A null recorder: not a deferred context
// of the attached device (until the next attach).
struct RecorderCache
{
    const void* pointer = nullptr;
    Recorder* recorder = nullptr;
    uint64_t epoch = 0;
};
thread_local RecorderCache tRecorder;

// The recorder of the deferred context a hook was given, while attached and FinishCommandList has its hook; null for
// the immediate context, for our own calls, and for a context that is no deferred context of the attached device.
// `claim`: a context seen for the first time gets one (the discards' hooks only find one: they are given the
// ID3D11DeviceContext1 pointer).
Recorder* DeferredRecorder(ID3D11DeviceContext* context, bool claim = true) noexcept
{
    if (!gAttached.load(std::memory_order_acquire) || tInside || !gDeferredHooked.load(std::memory_order_acquire)) return nullptr;
    if (context == gImmediate.load(std::memory_order_relaxed) || context == gImmediate1.load(std::memory_order_relaxed)) return nullptr;
    const uint64_t epoch = gEpoch.load(std::memory_order_acquire);
    RecorderCache& cache = tRecorder;
    Recorder* found = nullptr;
    if (cache.pointer == context && cache.epoch == epoch)
    {
        if (!cache.recorder) return nullptr;
        if (cache.recorder->Owns(context)) found = cache.recorder;
    }
    if (!found) found = FindRecorder(context);
    if (!found && claim)
    {
        found = ClaimRecorder(context, epoch);
        if (!found)
        {
            cache = RecorderCache{context, nullptr, epoch};
            return nullptr;
        }
    }
    if (!found) return nullptr;
    cache = RecorderCache{context, found, epoch};
    if (found->epoch != epoch) found->Restart(context, epoch);
    return found;
}

// Detached: what a recorder holds goes at its context's next FinishCommandList, so no view or texture of the game's
// stays alive in notes nobody will replay. Once let go, the recorder costs one compare a list until the next attach.
void LetGoDetached(ID3D11DeviceContext* context) noexcept
{
    if (tInside || gAttached.load(std::memory_order_acquire)) return;
    const RecorderCache& cache = tRecorder;
    Recorder* const found = cache.pointer == context && cache.recorder && cache.recorder->Owns(context) ? cache.recorder
                                                                                                          : FindRecorder(context);
    if (found && found->epoch) found->Drop();
}

// ---- mipbias.1: the pixel shader's samplers swapped for biased twins while the feed's DLSS upscales ----
// While SetMipBias holds a bias, the samplers the game binds to the pixel shader (PSSetSamplers) go on as twins of
// ours: the same description with the bias added to the game's own (mip_bias_policy.h says which samplers and how
// much). A twin is made the first time its sampler is bound at that bias, so samplers the game made at load, before the
// attach, are reached as well, and a new bias reaches every sampler at its next bind (a command list recorded before
// keeps the twins it was recorded with). The pixel shader's only: a vertex or domain shader's fetch (heightmaps) and a
// compute pass pick their mips on purpose. The immediate context's binds and deferred contexts' alike (Sekiro records
// its frame on deferred contexts). PSGetSamplers answers with the twin; a twin handed back to PSSetSamplers (a tool
// saving and restoring state) goes on as it is, by the mark in its private data.
//
// What a sampler was found to be is kept per sampler, with a watch in its private data whose last release (Direct3D
// destroying the sampler) takes the entry out, so an address that comes back is looked at again. A twin is held by its
// entry; one handed to a bind is AddRef'd under the lock first, so a twin replaced or let go meanwhile lives through the
// call. Twins whose sampler went are released at a later bind, not inside the runtime's destruction of the sampler. No
// Direct3D call is made while the table's lock is held (AddRef aside). Nothing of this is released at process exit.
// {6C1F0B52-93D4-4E2A-8B7D-5A0E2C9F41D3}: the watch on a sampler the game bound (SamplerWatch).
constexpr GUID kSamplerWatchGuid = {0x6c1f0b52, 0x93d4, 0x4e2a, {0x8b, 0x7d, 0x5a, 0x0e, 0x2c, 0x9f, 0x41, 0xd3}};
// {A47E2D19-0C68-4B5F-9E31-D82B6F0A7C45}: a twin of ours, with the bias it was made at (int32_t, hundredths).
constexpr GUID kTwinGuid = {0xa47e2d19, 0x0c68, 0x4b5f, {0x9e, 0x31, 0xd8, 0x2b, 0x6f, 0x0a, 0x7c, 0x45}};
// Samplers kept at once. Direct3D 11 keeps at most 4096 distinct sampler states per device.
constexpr size_t kMaxSamplers = 16384;

// The bias in force, in hundredths of a mip level. 0: the PSSetSamplers hook passes every call on after this load.
std::atomic<int32_t> gMipBiasCenti{0};
std::atomic<bool> gSamplersHooked{false};   // PlaceHooks placed the PSSetSamplers hook

enum class SamplerKind : uint8_t
{
    ePending,      // being looked at by the thread that first bound it
    eLeft,         // goes on as it is (its verdict says why, or another device's)
    eBiased,       // gets `twin`, made at `centi`
    eTwin,         // a twin of ours, handed back
};
struct SamplerEntry
{
    SamplerKind kind = SamplerKind::ePending;
    mip_bias::Verdict verdict = mip_bias::Verdict::eUnknown;
    bool otherDevice = false;
    int32_t centi = 0;
    ID3D11SamplerState* twin = nullptr;   // one reference of ours
};
struct SamplerTable
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<const void*, SamplerEntry> entries;
    std::vector<ID3D11SamplerState*> retired;     // twins whose sampler went, released at a later bind
    std::atomic<bool> anyRetired{false};
    // DescribeMipBias: samplers found per verdict (and another device's), twins made and refused, the table full.
    uint64_t verdicts[size_t(mip_bias::Verdict::eCount)]{};
    uint64_t otherDevice = 0, twinsMade = 0, twinsFailed = 0, unwatched = 0, full = 0, handedBack = 0;
    std::atomic<uint64_t> swapped{0};             // samplers bound as twins
    std::atomic<uint32_t> logged{0};              // one bit per verdict, then the failures below: logged once each
};
constexpr uint32_t kLoggedTwinFailed = 1u << 24, kLoggedUnwatched = 1u << 25, kLoggedFull = 1u << 26, kLoggedOtherDevice = 1u << 27;
std::atomic<SamplerTable*> gSamplers{nullptr};   // made at the first Attach, never freed

struct TableShared
{
    explicit TableShared(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockShared(&lock_); }
    ~TableShared() { ReleaseSRWLockShared(&lock_); }
    TableShared(const TableShared&) = delete;
    TableShared& operator=(const TableShared&) = delete;
    SRWLOCK& lock_;
};
struct TableExclusive
{
    explicit TableExclusive(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~TableExclusive() { ReleaseSRWLockExclusive(&lock_); }
    TableExclusive(const TableExclusive&) = delete;
    TableExclusive& operator=(const TableExclusive&) = delete;
    SRWLOCK& lock_;
};

bool FirstLog(SamplerTable& table, uint32_t bit) noexcept
{
    return !(table.logged.fetch_or(bit, std::memory_order_relaxed) & bit);
}

void LogSampler(const wchar_t* what, const D3D11_SAMPLER_DESC& desc, const wchar_t* detail) noexcept
{
    LogLine(L"mip bias: %ls: filter 0x%X address %u/%u/%u lod %.3g..%.3g bias %.2f%ls", what, unsigned(desc.Filter),
        unsigned(desc.AddressU), unsigned(desc.AddressV), unsigned(desc.AddressW), double(desc.MinLOD), double(desc.MaxLOD),
        double(desc.MipLODBias), detail ? detail : L"");
}

// The sampler is being destroyed: its entry goes, and its twin with it at a later bind.
void SamplerGone(const void* sampler) noexcept
{
    SamplerTable* const table = gSamplers.load(std::memory_order_acquire);
    if (!table) return;
    TableExclusive guard(table->lock);
    const auto found = table->entries.find(sampler);
    if (found == table->entries.end()) return;
    if (ID3D11SamplerState* const twin = found->second.twin) {
        try {
            table->retired.push_back(twin);
            table->anyRetired.store(true, std::memory_order_release);
        } catch (...) {}   // out of memory: the twin stays alive, unbound
    }
    table->entries.erase(found);
}

class SamplerWatch final : public IUnknown
{
public:
    explicit SamplerWatch(const void* sampler) noexcept : sampler_(sampler) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!left)
        {
            SamplerGone(sampler_);
            delete this;
        }
        return left;
    }

private:
    std::atomic<ULONG> refs_{1};
    const void* sampler_;
};

// Twins whose sampler went, released here: on a thread that binds samplers of the device, outside the runtime's
// destruction of the sampler and outside the table's lock.
void ReleaseRetired(SamplerTable& table) noexcept
{
    if (!table.anyRetired.load(std::memory_order_acquire)) return;
    std::vector<ID3D11SamplerState*> released;
    {
        TableExclusive guard(table.lock);
        released.swap(table.retired);
        table.anyRetired.store(false, std::memory_order_release);
    }
    for (ID3D11SamplerState* const twin : released) twin->Release();
}

// The first bind of a sampler, or of one whose twin was made at another bias: what it is, and its twin at `centi`.
// Returns the twin AddRef'd for the caller, or null: the game's goes on.
ID3D11SamplerState* MakeTwin(SamplerTable& table, ID3D11SamplerState* sampler, int32_t centi) noexcept
try
{
    bool fresh = false;
    SamplerEntry known;
    {
        TableExclusive guard(table.lock);
        auto found = table.entries.find(sampler);
        if (found == table.entries.end()) {
            if (table.entries.size() >= kMaxSamplers) {
                ++table.full;
                if (FirstLog(table, kLoggedFull))
                    LogLine(L"mip bias: more than %zu samplers are kept; the rest go on as they are", kMaxSamplers);
                return nullptr;
            }
            found = table.entries.emplace(sampler, SamplerEntry{}).first;
            fresh = true;
        }
        known = found->second;
        // Another thread looked at it meanwhile, or made the twin at this bias.
        if (!fresh && known.kind != SamplerKind::eBiased) return nullptr;
        if (!fresh && known.centi == centi && known.twin) {
            known.twin->AddRef();
            return known.twin;
        }
    }

    // Outside the lock: the sampler is alive through the call that binds it.
    D3D11_SAMPLER_DESC desc{};
    sampler->GetDesc(&desc);
    ComPtr<ID3D11Device> device;
    sampler->GetDevice(&device);
    SamplerKind kind = known.kind;
    mip_bias::Verdict verdict = known.verdict;
    bool otherDevice = known.otherDevice;
    if (fresh) {
        int32_t mark = 0;
        UINT size = sizeof(mark);
        if (SUCCEEDED(sampler->GetPrivateData(kTwinGuid, &size, &mark)) && size == sizeof(mark)) kind = SamplerKind::eTwin;
        else {
            mip_bias::Sampler shape;
            shape.filter = uint32_t(desc.Filter);
            shape.addressU = uint32_t(desc.AddressU);
            shape.addressV = uint32_t(desc.AddressV);
            shape.addressW = uint32_t(desc.AddressW);
            shape.mipLodBias = desc.MipLODBias;
            shape.minLod = desc.MinLOD;
            shape.maxLod = desc.MaxLOD;
            verdict = mip_bias::Classify(shape);
            otherDevice = !device || device.Get() != gDevice.load(std::memory_order_acquire);
            kind = !otherDevice && verdict == mip_bias::Verdict::eBias ? SamplerKind::eBiased : SamplerKind::eLeft;
        }
        // Its watch: the entry goes when the sampler does. A sampler that takes none is not kept, and so never biased.
        SamplerWatch* const watch = new (std::nothrow) SamplerWatch(sampler);
        const bool watched = watch && SUCCEEDED(sampler->SetPrivateDataInterface(kSamplerWatchGuid, watch));
        if (watch) watch->Release();
        if (!watched) {
            TableExclusive guard(table.lock);
            table.entries.erase(sampler);
            ++table.unwatched;
            if (FirstLog(table, kLoggedUnwatched)) LogSampler(L"a sampler took no watch and goes on as it is", desc, nullptr);
            return nullptr;
        }
    }

    ID3D11SamplerState* made = nullptr;
    HRESULT hr = S_OK;
    if (kind == SamplerKind::eBiased) {
        D3D11_SAMPLER_DESC biased = desc;
        biased.MipLODBias = mip_bias::Biased(desc.MipLODBias, centi);
        hr = device ? device->CreateSamplerState(&biased, &made) : E_FAIL;
        if (FAILED(hr) || !made) {
            if (made) made->Release();
            made = nullptr;
        } else if (made == sampler) {
            // The same description (the game's bias at the end of the range): nothing to swap.
            made->Release();
            made = nullptr;
            hr = S_FALSE;
        } else {
            // Direct3D 11 hands back the state object it has for a description: one the game bound itself (a sampler
            // of its own with this very bias) stays the game's and is not marked as ours.
            bool games = false;
            {
                TableShared guard(table.lock);
                const auto found = table.entries.find(made);
                games = found != table.entries.end() && found->second.kind != SamplerKind::eTwin;
            }
            const int32_t mark = centi;
            if (!games) made->SetPrivateData(kTwinGuid, sizeof(mark), &mark);
        }
    }

    ID3D11SamplerState* replaced = nullptr;
    ID3D11SamplerState* handed = nullptr;
    {
        TableExclusive guard(table.lock);
        const auto found = table.entries.find(sampler);
        if (found != table.entries.end()) {
            SamplerEntry& entry = found->second;
            if (fresh) {
                if (kind == SamplerKind::eTwin) ++table.handedBack;
                else if (otherDevice) ++table.otherDevice;
                else ++table.verdicts[size_t(verdict)];
            }
            entry.verdict = verdict;
            entry.otherDevice = otherDevice;
            if (kind == SamplerKind::eBiased && made) {
                replaced = entry.twin;
                entry.kind = SamplerKind::eBiased;
                entry.centi = centi;
                entry.twin = made;
                made->AddRef();
                handed = made;
                ++table.twinsMade;
            } else if (kind == SamplerKind::eBiased) {
                // No twin at this bias: the sampler goes on as it is from here on.
                replaced = entry.twin;
                entry.kind = SamplerKind::eLeft;
                entry.twin = nullptr;
                if (hr != S_FALSE) ++table.twinsFailed;
            } else entry.kind = kind;
            made = nullptr;
        }
    }
    if (made) made->Release();            // the entry went meanwhile
    if (replaced) replaced->Release();    // a twin at another bias; a bind holding it has its own reference

    // What was biased and why, once per kind.
    if (fresh && kind == SamplerKind::eLeft) {
        if (otherDevice) {
            if (FirstLog(table, kLoggedOtherDevice)) LogSampler(L"another device's sampler goes on as it is", desc, nullptr);
        } else if (FirstLog(table, 1u << uint32_t(verdict))) {
            wchar_t why[48]{};
            swprintf_s(why, L" (%hs)", mip_bias::VerdictName(verdict));
            LogSampler(L"a sampler goes on as it is", desc, why);
        }
    }
    if (handed && FirstLog(table, 1u << uint32_t(mip_bias::Verdict::eBias))) {
        wchar_t detail[48]{};
        swprintf_s(detail, L" -> %.2f", double(mip_bias::Biased(desc.MipLODBias, centi)));
        LogSampler(L"a sampler is biased", desc, detail);
    }
    if (kind == SamplerKind::eBiased && !handed && hr != S_FALSE && FirstLog(table, kLoggedTwinFailed)) {
        wchar_t detail[48]{};
        swprintf_s(detail, L" (CreateSamplerState 0x%08X)", unsigned(hr));
        LogSampler(L"a twin could not be made; the sampler goes on as it is", desc, detail);
    }
    return handed;
}
catch (...)
{
    return nullptr;
}

// The twin to bind in place of `sampler` at `centi`, AddRef'd for the caller; null: the game's goes on.
ID3D11SamplerState* TwinFor(SamplerTable& table, ID3D11SamplerState* sampler, int32_t centi) noexcept
{
    {
        TableShared guard(table.lock);
        const auto found = table.entries.find(sampler);
        if (found != table.entries.end()) {
            const SamplerEntry& entry = found->second;
            if (entry.kind != SamplerKind::eBiased) return nullptr;
            if (entry.centi == centi && entry.twin) {
                entry.twin->AddRef();
                return entry.twin;
            }
        }
    }
    return MakeTwin(table, sampler, centi);
}

// PSSetSamplers' work while a bias is in force: `pass` gets the twins (AddRef'd; the hook releases them after the call)
// where there are any, the game's samplers elsewhere. False: none was swapped, the game's array goes on.
bool SwapSamplers(UINT count, ID3D11SamplerState* const* samplers, ID3D11SamplerState** pass, int32_t centi) noexcept
{
    SamplerTable* const table = gSamplers.load(std::memory_order_acquire);
    if (!table) return false;
    ReleaseRetired(*table);
    uint64_t swapped = 0;
    for (UINT index = 0; index < count; ++index) {
        pass[index] = samplers[index];
        if (!samplers[index]) continue;
        if (ID3D11SamplerState* const twin = TwinFor(*table, samplers[index], centi)) {
            pass[index] = twin;
            ++swapped;
        }
    }
    if (swapped) table->swapped.fetch_add(swapped, std::memory_order_relaxed);
    return swapped != 0;
}

// ---- from the hooks ----
inline void CountDraw(ID3D11DeviceContext* context, UINT vertices = 1, UINT instances = 1) noexcept
{
    // tInside: a call another hooked body handed on (Passing), a list's replay, or a draw of our own.
    if (!gAttached.load(std::memory_order_acquire) || tInside) return;
    const bool observed = context == gImmediate.load(std::memory_order_relaxed);
    // A deferred context's draw is counted for the list it records.
    if (!observed)
        if (Recorder* const recorder = DeferredRecorder(context))
        {
            ++recorder->pendingDraws;
            return;
        }
    if (observed && gOutputBound.load(std::memory_order_relaxed)) {
        Locked guard;
        if (State* state = Live()) state->OutputDraw(vertices,instances);
    }
    std::atomic<uint32_t>& counter = observed ? gPendingDraws : gOtherCalls;
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    std::atomic<uint64_t>& diagnosed = observed ? gDiagnosedDraws : gDiagnosedOther;
    diagnosed.store(diagnosed.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (observed && gRedirectLive.load(std::memory_order_relaxed))
        gWindowDraws.store(gWindowDraws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// OpenRedirect's window: a draw of the game's while its own view of the target is bound is its stretch of the smaller
// image over the interface, and is left out.
inline bool SkipDraw(const void* context) noexcept
{
    if (!gSkipDraws.load(std::memory_order_relaxed) || tInside || context != gImmediate.load(std::memory_order_relaxed)) return false;
    gSkippedDraws.store(gSkippedDraws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return true;
}

// State::HoldViewports for a draw of `vertices` x `instances` on the observed context; false for every other draw (one
// atomic load while no offset is set) and for the scene's own quads.
bool HoldJitter(const void* context, uint32_t vertices, uint32_t instances) noexcept;
void ReleaseJitter() noexcept;
// State::GameEffectDraw for a draw of `vertices` x `instances` on the observed context; false for every other draw (one
// atomic load while SetGameEffects watches nothing). True: the draw is left out.
bool LeaveOutEffect(const void* context, uint32_t vertices, uint32_t instances) noexcept;

// Whether a call is the observed context's and not one of our own on it.
// Whether a Map or Unmap is the game's own on the observed context (ue4view.1). Calls from other contexts are not
// counted among gOtherCalls: deferred contexts map what they record all the time.
inline bool ViewContext(const void* context) noexcept
{
    return gAttached.load(std::memory_order_acquire) && !tInside && context == gImmediate.load(std::memory_order_relaxed);
}

// The Map hook's work: a write to a whole constant buffer of a watched size is noted with where the game writes it,
// for the Unmap hook to copy.
void ViewMapped(ID3D11Resource* resource, const void* data) noexcept
{
    // slowspells.1: most of what a game writes ends here, once the camera's buffers are known.
    const bool alone = gCameraAlone.load(std::memory_order_acquire);
    const bool owner = alone && CameraOwner(resource);
    if (alone && !owner && !ViewSizesWatched()) return;
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return;
    D3D11_BUFFER_DESC desc{};
    static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
    if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || desc.ByteWidth < 64) return;
    bool watched = owner;
    for (const std::atomic<uint32_t>& size : gViewSizes) watched = watched || size.load(std::memory_order_relaxed) == desc.ByteWidth;
    const uint64_t turns = gCameraTurns.load(std::memory_order_relaxed);
    if (!alone && (!turns || live_policy::CameraTurn(reinterpret_cast<uintptr_t>(resource), turns)))
        for (const std::atomic<uint32_t>& size : gCameraSizes)
            watched = watched || size.load(std::memory_order_relaxed) == desc.ByteWidth;
    if (!watched) return;
    AcquireSRWLockExclusive(&gViews.lock);
    ViewStore::Pending* slot = nullptr;
    for (ViewStore::Pending& pending : gViews.pending)
        if (pending.buffer == resource) slot = &pending;
    for (ViewStore::Pending& pending : gViews.pending)
        if (!slot && !pending.buffer) slot = &pending;
    if (slot) {
        slot->buffer = resource;
        slot->data = data;
        slot->floats = (std::min)(desc.ByteWidth / 4, kViewFloats);
    } else ++gViews.dropped;
    uint32_t mapped = 0;
    for (const ViewStore::Pending& pending : gViews.pending) mapped += pending.buffer ? 1u : 0u;
    gViewMapped.store(mapped, std::memory_order_release);
    ReleaseSRWLockExclusive(&gViews.lock);
}

// The Unmap hook's work, before the mapping goes: what the game wrote into a noted buffer is copied into its entry
// (the buffer's own, or the one written longest ago).
void ViewUnmapping(ID3D11Resource* resource) noexcept
{
    AcquireSRWLockExclusive(&gViews.lock);
    uint32_t mapped = 0;
    for (ViewStore::Pending& pending : gViews.pending)
    {
        if (pending.buffer && pending.buffer != resource) ++mapped;
        if (pending.buffer != resource) continue;
        ViewEntry* entry = nullptr;
        for (ViewEntry& candidate : gViews.entries)
            if (candidate.buffer == resource) entry = &candidate;
        if (!entry) {
            entry = &gViews.entries[0];
            for (ViewEntry& candidate : gViews.entries)
                if (candidate.written < entry->written) entry = &candidate;
        }
        std::memcpy(entry->values, pending.data, size_t(pending.floats) * sizeof(float));
        entry->buffer = resource;
        entry->floats = pending.floats;
        entry->written = ++gViews.writes;
        pending = ViewStore::Pending{};
    }
    gViewMapped.store(mapped, std::memory_order_release);
    ReleaseSRWLockExclusive(&gViews.lock);
}

inline bool Watching(const void* context, const std::atomic<const void*>& observed) noexcept
{
    if (!gAttached.load(std::memory_order_acquire) || tInside) return false;
    if (context == observed.load(std::memory_order_relaxed)) return true;
    gOtherCalls.store(gOtherCalls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return false;
}

// SetWholeParts: the game's viewports (scissors) with the scene's part made whole in `whole`, or as they are. A game that
// asks for them back is told the whole ones, and setting those again changes nothing.
inline uint64_t WholeScreen(const void* context) noexcept
{
    const uint64_t screen = gWholeScreen.load(std::memory_order_acquire);
    return screen && !tInside && gAttached.load(std::memory_order_acquire) && context == gImmediate.load(std::memory_order_relaxed)
        ? screen : 0;
}
const D3D11_VIEWPORT* WholeViewports(uint64_t screen, UINT count, const D3D11_VIEWPORT* viewports,
    D3D11_VIEWPORT (&whole)[kMaxViewports]) noexcept
{
    if (!viewports || !count || count > kMaxViewports) return viewports;
    bool any = false;
    for (UINT index = 0; index < count; ++index) {
        whole[index] = viewports[index];
        any |= creation_policy::WholeView(viewports[index].TopLeftX, viewports[index].TopLeftY, viewports[index].Width,
            viewports[index].Height, uint32_t(screen >> 32), uint32_t(screen), whole[index].Width, whole[index].Height);
    }
    return any ? whole : viewports;
}
const D3D11_RECT* WholeScissors(uint64_t screen, UINT count, const D3D11_RECT* rects, D3D11_RECT (&whole)[kMaxViewports]) noexcept
{
    if (!rects || !count || count > kMaxViewports) return rects;
    bool any = false;
    for (UINT index = 0; index < count; ++index) {
        whole[index] = rects[index];
        float width = 0.0f, height = 0.0f;
        if (!creation_policy::WholeView(float(rects[index].left), float(rects[index].top), float(rects[index].right),
                float(rects[index].bottom), uint32_t(screen >> 32), uint32_t(screen), width, height))
            continue;
        whole[index].right = LONG(width);
        whole[index].bottom = LONG(height);
        any = true;
    }
    return any ? whole : rects;
}

// The Unmap hook, before the write it ends is copied (passcamera.1): where it changes the scene's camera in its buffer, the
// draws so far ran with the one it had, and are counted with that. A pass is not one camera's alone: a first-person
// game draws the hands into the scene's targets with a lens of their own (Unity's Render Objects with a camera override),
// and only the last camera of a pass was seen before, however few draws it had.
void CameraChanging(ID3D11Resource* resource) noexcept
{
    const uint32_t place = gCameraPlace.load(std::memory_order_relaxed);
    if (place >= kViewFloats || !gPendingDraws.load(std::memory_order_relaxed) || !gCameraRead.load(std::memory_order_relaxed)) return;
    bool changes = false;
    AcquireSRWLockShared(&gViews.lock);
    for (const ViewStore::Pending& pending : gViews.pending)
        for (const ViewEntry& entry : gViews.entries)
            if (pending.buffer == resource && entry.buffer == resource && pending.floats >= place + 16 && entry.floats >= place + 16)
                changes = std::memcmp(entry.values + place, static_cast<const float*>(pending.data) + place, 16 * sizeof(float)) != 0;
    ReleaseSRWLockShared(&gViews.lock);
    if (!changes) return;
    Locked lock;
    if (State* const state = Live()) state->FlushDraws();
}

// True: `passViews` and `passDepth` go on in place of the game's (OpenRedirect's window).
bool OnTargets(UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth, ID3D11RenderTargetView** passViews,
    ID3D11DepthStencilView*& passDepth) noexcept
{
    const cost::Timer timer(cost::kTargets);
    Locked lock;
    State* const state = Live();
    if (!state) return false;
    // First, while the table is as the game's calls left it.
    PlaceShownBodies(state->immediate_.Get(), state->immediate1_.Get());
    state->Bind(count, views, depth);
    const bool swapped = gRedirectLive.load(std::memory_order_acquire) && state->redirect_.open
        && state->RedirectBind(count, views, depth, passViews, passDepth);
    if (gJitterLive.load(std::memory_order_acquire) && !swapped) state->SettleViewports();
    return swapped;
}

// ClearState is about to run: nothing stays bound, and the rasteriser's viewports go with everything else.
void OnCleared() noexcept
{
    Locked lock;
    State* const state = Live();
    if (!state) return;
    state->Bind(0, nullptr, nullptr);
    state->drawnColour_.Reset();
    if (gJitterLive.load(std::memory_order_acquire) || state->redirect_.open) state->ForgetViewports();
    if (state->redirect_.open)
    {
        state->ForgetWindowReads();
        state->redirect_.substituted = false;
        gSkipDraws.store(false, std::memory_order_relaxed);
    }
}

bool HoldJitter(const void* context, uint32_t vertices, uint32_t instances) noexcept
{
    if (!gJitterLive.load(std::memory_order_acquire) || tInside || !census_policy::FullscreenDraw(vertices, instances)
        || context != gImmediate.load(std::memory_order_relaxed))
        return false;
    Locked lock;
    State* const state = Live();
    if (!state || !state->HoldViewports()) return false;
    gHeldDraws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void ReleaseJitter() noexcept
{
    Locked lock;
    if (State* const state = Live()) state->ReleaseViewports();
}

bool LeaveOutEffect(const void* context, uint32_t vertices, uint32_t instances) noexcept
{
    const uint32_t asked = gEffects.load(std::memory_order_acquire);
    if (!asked || tInside || !census_policy::FullscreenDraw(vertices, instances) || context != gImmediate.load(std::memory_order_relaxed))
        return false;
    const cost::Timer timer(cost::kPasses);
    TaaPending pending;
    bool replaced = false;
    {
        Locked lock;
        State* const state = Live();
        replaced = state && state->GameEffectDraw(asked, &pending);
    }
    if (!pending.ready) return replaced;
    bool done = false;
    tTaaMiss = "no_handler";
    if (const TaaHandler handler = gTaaHandler.load(std::memory_order_acquire)) {
        tTaaMiss = nullptr;
        ++tInside;
        done = handler(pending.pass);
        --tInside;
    }
    Locked lock;
    if (State* state = Live()) state->TaaEventDone(done, pending.output.Get());
    return done; // failure: caller executes the game's original draw exactly once
}

// A compute pass about to run on the observed context while SetGameEffects watches (alpha.25). True: the pass ran
// already, through `run`, in the game's anti-aliasing's place (State::GameEffectDispatch).
// `groupsX`, `groupsY`: the pass's thread groups (0: not known, DispatchIndirect). Where DLSS takes the place of
// Unreal's anti-aliasing pass (alpha.29) the TAA handler gets the pass here, once the lock is let go.
bool ReplaceDispatch(const void* context, RunPass run, void* call, uint32_t groupsX, uint32_t groupsY) noexcept
{
    const uint32_t asked = gEffects.load(std::memory_order_acquire);
    if (!asked || tInside || context != gImmediate.load(std::memory_order_relaxed)) return false;
    const cost::Timer timer(cost::kPasses);
    TaaPending pending;
    bool replaced = false;
    {
        Locked lock;
        State* const state = Live();
        replaced = state && state->GameEffectDispatch(asked, run, call, groupsX, groupsY, &pending);
    }
    if (pending.ready)
    {
        const TaaHandler handler = gTaaHandler.load(std::memory_order_acquire);
        bool done = false;
        tTaaMiss = handler ? nullptr : "no_handler";
        if (handler)
        {
            // The handler's own calls on the context are none of the hooks' business.
            ++tInside;
            done = handler(pending.pass);
            --tInside;
        }
        // Not taken: the game's pass, skipped for DLSS, runs after all and its own image stands.
        if (!done && pending.run)
        {
            ++tInside;
            pending.run(pending.call);
            --tInside;
        }
        Locked lock;
        if (State* const state = Live()) state->TaaEventDone(done);
    }
    return replaced;
}

// After the TAA handler (alpha.29). Not taken: the pass's own image stands, and so does its anti-aliasing for the
// rest of the frame (the present's capture reports it kept).
void State::TaaEventDone(bool done, ID3D11Texture2D* pixelOutput) noexcept
{
    if (done)
    {
        // A successful pixel replacement bypasses CountDraw. It still produced
        // colour and the next frame may read this very texture as its history.
        if (pixelOutput) {
            TouchTexture(effects_.drawn, effects_.drawnCount, kEffectTextures, pixelOutput);
            if (boundColour_ && drawnColour_.Get() != boundColour_) drawnColour_ = boundColour_;
        }
        ++taaEvents_;
        if (!taaEventLogged_)
        {
            taaEventLogged_ = true;
            LogLine(L"DLSS took the place of the game's anti-aliasing pass: its image is in the pass's output before the rest of "
                L"the frame is drawn");
        }
        return;
    }
    ++taaEventMisses_;
    // The provider can decline during warm-up *after* CaptureFrame closed
    // the observer. The original pixel draw will run, but Book will no longer
    // see it. Keep that output as history so the next TAA pass can be judged.
    if (pixelOutput && !tracking_.frameOpen)
        TouchTexture(effects_.drawn, effects_.drawnCount, kEffectTextures, pixelOutput);
    if (taaLeftOutFrame_ == frame_) taaLeftOutFrame_ = 0;
    // globalfix.1: the handler's reason (NoteTaaMiss), logged at the first miss and whenever it changes. Before, the
    // line pointed at the bridge's lines, which the OptiScaler route never writes (Stray, beta 1).
    const char* const why = tTaaMiss && *tTaaMiss ? tTaaMiss : "unknown";
    tTaaMiss = nullptr;
    if (taaMissLines_ < kTaaMissLogs && (!taaMissLogged_ || strcmp(why, taaMissLogged_)))
    {
        ++taaMissLines_;
        taaMissLogged_ = why;
        LogLine(L"DLSS did not take the place of the game's anti-aliasing pass (%hs; miss %llu, %llu taken): the pass's own "
            L"image stands%hs", why, static_cast<unsigned long long>(taaEventMisses_), static_cast<unsigned long long>(taaEvents_),
            taaMissLines_ == kTaaMissLogs ? "; further reasons are not logged" : "");
    }
}

bool OnScissors(UINT count, const D3D11_RECT* rects) noexcept
{
    Locked lock;
    State* const state = Live();
    return state && state->ScissorsSet(count, rects);
}

bool OnColourCleared(ID3D11RenderTargetView* view, const FLOAT* colour) noexcept
{
    Locked lock;
    State* const state = Live();
    if (state && view && gEffects.load(std::memory_order_relaxed)) {
        state->FlushDraws();
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        if (state->KnownOutput(resource.Get())) state->overlay_.Clear();
        if (state->scaleUrp_ && resource && state->blit_.candidate.target)
            state->blit_.Write(EffectSerial(resource.Get(), false));
        state->graph_.trace.Transfer(reinterpret_cast<uintptr_t>(resource.Get()), 0, graph::Kind::Clear);
    }
    return state && state->redirect_.open && state->RedirectCleared(view, colour);
}

bool OnShaderReads(UINT start, UINT count, ID3D11ShaderResourceView* const* views, ID3D11ShaderResourceView** pass) noexcept
{
    Locked lock;
    State* const state = Live();
    return state && state->RedirectReads(start, count, views, pass);
}

// The game's RSSetViewports. True: it went on from here, in moved form.
bool OnViewports(UINT count, const D3D11_VIEWPORT* viewports) noexcept
{
    Locked lock;
    State* const state = Live();
    return state && state->ViewportsSet(count, viewports);
}

void OnViewportsRead(UINT room, D3D11_VIEWPORT* viewports) noexcept
{
    Locked lock;
    if (const State* const state = Live()) state->ViewportsRead(room, viewports);
}

void OnDepthCleared(ID3D11DepthStencilView* view, UINT flags, float value, UINT8 stencil) noexcept
{
    Locked lock;
    State* const state = Live();
    if (!state) return;
    if (flags & D3D11_CLEAR_DEPTH) state->DepthCleared(view, value);
    if (gRedirectLive.load(std::memory_order_acquire)) state->RedirectDepthCleared(view, flags, value, stencil);
}

// True: the discard is left out (OpenRedirect's target).
bool OnDiscard(ID3D11Resource* resource, ID3D11View* view) noexcept
{
    Locked lock;
    State* const state = Live();
    if (!state) return false;
    ComPtr<ID3D11Resource> viewed;
    if (!resource && view)
    {
        view->GetResource(&viewed);
        resource = viewed.Get();
    }
    if (gRedirectLive.load(std::memory_order_acquire) && state->RedirectDiscarded(resource)) return true;
    state->Discarded(resource);
    return false;
}

// The immediate context is about to run a command list: the draws so far belong to the targets bound now, and the
// list's notes are replayed (State::ListExecuting).
void OnListExecuting(ID3D11CommandList* commands, ListCapture& captured) noexcept
{
    const ComPtr<ListNotes> notes = NotesOf(commands);   // before the lock: GetPrivateData takes the runtime's own
    Locked lock;
    State* const state = Live();
    if (!state) return;
    state->FlushDraws();
    state->ListExecuting(notes.Get(), captured);
}

// SwapDeviceContextState is about to replace the context's whole state: the draws so far belong to the targets bound
// now. A state object the game swaps out keeps what the context holds and may come back: it gets the game's own
// viewports. Until the swap is over nothing of ours is called on the context.
void OnStateLeaving() noexcept
{
    Locked lock;
    State* const state = Live();
    if (!state) return;
    state->FlushDraws();
    if (gJitterLive.load(std::memory_order_acquire)) state->RestoreViewports();
    state->swapping_ = true;
}

// `viewportsReplaced`: the rasteriser does not hold what it held before the call (a list run without restoring the
// context's state leaves none, a swapped-in state object brings its own). `listEnded`: the call was a command list.
void OnStateReplaced(bool viewportsReplaced, bool listEnded, const ListCapture* captured = nullptr) noexcept
{
    Locked lock;
    State* const state = Live();
    if (!state) return;
    // Nothing a command list replayed through the draw hooks is counted.
    if (captured) state->ListExecuted(*captured);
    gPendingDraws.store(0, std::memory_order_relaxed);
    state->swapping_ = false;
    // After a list, the targets it left bound leave with it (State::Bind holds their velocity segments open).
    state->listBoundary_ = listEnded;
    state->Resync();
    state->listBoundary_ = false;
    // The redirect's views and scaled viewports went with a state that was replaced (a list run without restoring, a
    // swapped-in state object): what the context holds now is the game's, as the replacement brought it. A list run
    // with restoring gives back what was there, ours included.
    if (state->redirect_.open && viewportsReplaced)
    {
        state->ForgetWindowReads();
        state->redirect_.substituted = false;
        gSkipDraws.store(false, std::memory_order_relaxed);
        state->ForgetViewports();
    }
    if (!gJitterLive.load(std::memory_order_acquire)) return;
    if (viewportsReplaced) state->ForgetViewports();
    state->SettleViewports();
}

// ---- hooks ----
// One trampoline for each hooked body of a slot.
template<int Index, int Body> void* gTrampoline = nullptr;
template<class Fn, int Index, int Body> Fn Original() noexcept { return reinterpret_cast<Fn>(gTrampoline<Index, Body>); }

using DrawFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, INT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, UINT, INT, UINT);
using DrawAutoFn = void(STDMETHODCALLTYPE*)(C*);
using DrawIndirectFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Buffer*, UINT);
using DispatchFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, UINT);
using DispatchIndirectFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Buffer*, UINT);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, UINT);
using SetTargetsFn =void(STDMETHODCALLTYPE*)(C*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using SetTargetsAndViewsFn = void(STDMETHODCALLTYPE*)(C*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT,
    ID3D11UnorderedAccessView* const*, const UINT*);
using SetViewportsFn = void(STDMETHODCALLTYPE*)(C*, UINT, const D3D11_VIEWPORT*);
using GetViewportsFn = void(STDMETHODCALLTYPE*)(C*, UINT*, D3D11_VIEWPORT*);
using SetScissorsFn = void(STDMETHODCALLTYPE*)(C*, UINT, const D3D11_RECT*);
using SetReadsFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, ID3D11ShaderResourceView* const*);
using SetSamplersFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, ID3D11SamplerState* const*);
using ClearColourFn = void(STDMETHODCALLTYPE*)(C*, ID3D11RenderTargetView*, const FLOAT*);
using ClearDepthFn = void(STDMETHODCALLTYPE*)(C*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using ExecuteFn = void(STDMETHODCALLTYPE*)(C*, ID3D11CommandList*, BOOL);
using ClearStateFn = void(STDMETHODCALLTYPE*)(C*);
using FinishFn = HRESULT(STDMETHODCALLTYPE*)(C*, BOOL, ID3D11CommandList**);
using DiscardResourceFn = void(STDMETHODCALLTYPE*)(C1*, ID3D11Resource*);
using DiscardViewFn = void(STDMETHODCALLTYPE*)(C1*, ID3D11View*);
using DiscardView1Fn = void(STDMETHODCALLTYPE*)(C1*, ID3D11View*, const D3D11_RECT*, UINT);
using SwapStateFn = void(STDMETHODCALLTYPE*)(C1*, ID3DDeviceContextState*, ID3DDeviceContextState**);

// The bodies one slot has been seen to show on one device: on the immediate context the ordinary one and the
// after-Flush one, and both again while multithread protection is on (the file's head); a deferred context's own (one
// on Windows 11 build 26300, WARP); and room for more.
constexpr int kBodies = 8;

// A slot's hook exists once for each of them, every instance with its own trampoline. A body may hand its call on to
// another body of its slot (the after-Flush ones all do), so while one runs nothing these hooks see on the thread is
// observed: one call of the game's is observed once, by the outermost hook it passes.
struct Passing
{
    Passing() noexcept { ++tInside; }
    ~Passing() noexcept { --tInside; }
    Passing(const Passing&) = delete;
    Passing& operator=(const Passing&) = delete;
};

// Unity leaves views from earlier passes bound. The runtime can strip
// reflection, but SM4/5 pixel shaders still declare their SRV registers.
// Absent or unsupported bytecode keeps the conservative all-slots check.
constexpr GUID kPixelSlots = {0xa2729a26,0x0bb7,0x448b,{0xbe,0xb2,0x79,0x17,0xb5,0xca,0x64,0xff}};
struct PixelSlots
{
    uint32_t bits[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT / 32]{};
    bool Has(UINT slot) const noexcept { return (bits[slot / 32] & (1u << (slot % 32))) != 0; }

    bool Read(const void* code, size_t size) noexcept
    {
        using namespace shader_threads;
        uint32_t bytes = 0;
        const auto* data = FindPart(code, size, FourCC('S','H','E','X'), bytes);
        if (!data) data = FindPart(code, size, FourCC('S','H','D','R'), bytes);
        if (!data || bytes < 8 || bytes % 4) return false;
        const auto word = [data](uint32_t i) { return ReadWord(data + size_t(i) * 4); };
        if ((word(0) != 0x40 && word(0) != 0x41 && word(0) != 0x50) || word(1) != bytes / 4) return false;
        const uint32_t end = bytes / 4;
        uint32_t at = 2;
        for (uint32_t steps = 0; at < end && steps < 4096; ++steps) {
            const auto token = word(at);
            const uint32_t op = token & 0x7ff;
            uint32_t count = (token >> 24) & 0x7f;
            if (op == 53) { // CUSTOMDATA
                if (end - at < 2 || (count = word(at + 1)) < 2) return false;
            }
            if (!count || count > end - at) return false;
            if (op == 88) { // DCL_RESOURCE, one immediate 32-bit register index
                if (count != 4 || token >> 31 || (word(at + 1) & 0xffffff00u) != 0x00107000u) return false;
                const auto slot = word(at + 2);
                if (slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) return false;
                bits[slot / 32] |= 1u << (slot % 32);
            }
            at += count;
        }
        return at == end;
    }
};

// Unity's scriptable pipelines can scale an intermediate camera image into a
// window-sized back buffer without ever running CameraEvent.AfterEverything.
// Keep the game's own shader, UVs, output transfer function and subsequent HUD.
// The handler independently checks the current swap-chain buffer and device.
class ScaleBinding
{
    ID3D11DeviceContext* context_ = nullptr;
    ComPtr<ID3D11ShaderResourceView> original_;
    UINT slot_ = 0;
public:
    ScaleBinding(ID3D11DeviceContext* context, UINT vertices, UINT instances) noexcept
    {
        if (!gWatchScale.load(std::memory_order_acquire) || tInside || instances != 1
            || (vertices != 3 && vertices != 4 && vertices != 6)
            || context != gImmediate.load(std::memory_order_relaxed)) return;
        ColourPass pass;
        ScaleHandler handler = nullptr;
        ComPtr<ID3D11Texture2D> picture, output;
        {
            Locked lock;
            State* const s = Live();
            if (!s || !s->scaleHandler_ || s->immediate_.Get() != context || s->swapping_
                || s->redirect_.open || !s->boundColour_) return;
            auto& path = s->blit_;
            auto& stats = s->scaleStats_;
            const bool urp = s->scaleUrp_;
            const bool tracing = urp && path.candidate.target;
            // The handler closes depth capture. Continue observing the later
            // native blit without submitting a second scene in this frame.
            const bool open = s->tracking_.frameOpen && s->tracking_.mainDepth >= 0;
            if (!open && !tracing) return;
            bool scaledDepth = false;
            if (open) {
                s->FlushDraws();
                const auto& depth = s->tracking_.depth[s->tracking_.mainDepth];
                const auto region = urp ? s->FrameRegion(depth.width, depth.height)
                                        : live_policy::SceneRegion{depth.width, depth.height};
                scaledDepth = depth.frameDraws && depth.seenFrame == s->frame_ && !region.x && !region.y
                    && region.width == s->scaleWidth_ && region.height == s->scaleHeight_
                    && region.width < s->outputWidth_ && region.height < s->outputHeight_;
                if (scaledDepth) ++stats.depth;
            }
            if (!scaledDepth && !tracing) return;
            ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            context->OMGetRenderTargets(UINT(std::size(targets)), targets, nullptr);
            ComPtr<ID3D11RenderTargetView> target;
            target.Attach(targets[0]);
            bool single = true;
            for (UINT n = 1; n < std::size(targets); ++n)
                if (targets[n]) { single = false; targets[n]->Release(); }
            if (!single || !target || target.Get() != s->boundColour_) return;
            D3D11_RENDER_TARGET_VIEW_DESC rtv{};
            target->GetDesc(&rtv);
            if (rtv.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || rtv.Texture2D.MipSlice) return;
            ComPtr<ID3D11Resource> destination;
            target->GetResource(&destination);
            if (!destination || FAILED(destination.As(&output))) return;
            D3D11_TEXTURE2D_DESC dst{};
            output->GetDesc(&dst);
            if (dst.Width != s->outputWidth_ || dst.Height != s->outputHeight_ || dst.SampleDesc.Count != 1
                || dst.ArraySize != 1) return;
            ++stats.native;
            if (!PlainPixelTarget(context, dst.Width, dst.Height, true, urp)) return;
            ++stats.plain;
            const uint64_t destId = urp ? EffectSerial(output.Get(), true) : 0;
            ComPtr<ID3D11PixelShader> shader;
            if (urp) {
                context->PSGetShader(&shader, nullptr, nullptr);
                if (!shader || !destId) return;
            }
            PixelSlots slots{};
            UINT bytes = sizeof(slots);
            const bool declared = shader && SUCCEEDED(shader->GetPrivateData(kPixelSlots, &bytes, &slots))
                && bytes == sizeof(slots);
            if (declared) ++stats.declared;

            // Exactly one current-frame color at the requested render size.
            // Ignore LUTs, depth and history. Do not choose between ambiguous inputs.
            ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
            context->PSGetShaderResources(0, UINT(std::size(views)), views);
            bool ambiguous = false;
            unsigned nativeReads = 0;
            uint64_t nativeSource = 0;
            for (UINT i = 0; i < std::size(views); ++i) {
                if (!views[i]) continue;
                ComPtr<ID3D11ShaderResourceView> view;
                view.Attach(views[i]);
                if (declared && !slots.Has(i)) continue;
                D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
                view->GetDesc(&desc);
                if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.Texture2D.MostDetailedMip
                    || (TypelessOf(desc.Format) == DXGI_FORMAT_UNKNOWN && desc.Format != DXGI_FORMAT_R11G11B10_FLOAT)) continue;
                ComPtr<ID3D11Resource> resource;
                view->GetResource(&resource);
                if (!resource) continue;
                ComPtr<ID3D11Texture2D> texture;
                if (FAILED(resource.As(&texture))) continue;
                D3D11_TEXTURE2D_DESC src{};
                texture->GetDesc(&src);
                if (src.ArraySize != 1 || src.SampleDesc.Count != 1 || !CopyFamily(src.Format, desc.Format)) continue;
                if (tracing && src.Width == dst.Width && src.Height == dst.Height) {
                    ++nativeReads;
                    nativeSource = EffectSerial(texture.Get(), false);
                }
                if (!scaledDepth || src.Width != s->scaleWidth_ || src.Height != s->scaleHeight_
                    || !(src.BindFlags & D3D11_BIND_RENDER_TARGET)
                    || !HasTexture(s->effects_.drawn, s->effects_.drawnCount, resource.Get())) continue;
                if (picture) { ambiguous = true; continue; }
                picture = texture;
                original_ = view;
                slot_ = i;
                pass.format = desc.Format;
            }
            if (tracing) path.Write(destId, nativeReads == 1 && !picture ? nativeSource : 0);
            if (ambiguous) { ++stats.ambiguous; return; }
            if (!picture) { ++stats.missing; return; }
            if (urp && destId != path.screen) {
                ++stats.offscreen;
                // No extrapolation from dimensions. The same target and
                // shader must already have led to this display twice.
                if (!path.screen) return;
                path.Begin({destId, EffectSerial(shader.Get(), true), slot_, pass.format});
                if (!path.Trusted()) return;
                path.attempted = true;
                ++stats.forwarded;
            } else ++stats.direct;
            ++stats.calls;
            pass.picture = picture.Get();
            pass.width = s->scaleWidth_;
            pass.height = s->scaleHeight_;
            pass.output = output.Get();
            pass.outputWidth = dst.Width;
            pass.outputHeight = dst.Height;
            pass.outputFormat = dst.Format;
            handler = s->scaleHandler_;
        }
        // CaptureFrame re-enters the observer. Never hold its lock across the
        // handler. The immediate context owns the temporary read until restore.
        Passing passing;
        ComPtr<ID3D11ShaderResourceView> replacement;
        if (!handler(pass, replacement.GetAddressOf()) || !replacement) return;
        context->PSSetShaderResources(slot_, 1, replacement.GetAddressOf());
        context_ = context;
    }
    ~ScaleBinding() noexcept
    {
        if (!context_) return;
        Passing passing;
        context_->PSSetShaderResources(slot_, 1, original_.GetAddressOf());
    }
};

void NoteTransfer(C* context, ID3D11Resource* dst, ID3D11Resource* src, graph::Kind kind) noexcept
{
    if (tInside || !dst || !src || !gEffects.load(std::memory_order_relaxed)
        || context != gImmediate.load(std::memory_order_relaxed)) return;
    D3D11_RESOURCE_DIMENSION dim{};
    dst->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return;
    Locked guard;
    if (State* state = Live()) {
        state->FlushDraws();
        if (state->KnownOutput(dst)) {
            if (kind == graph::Kind::Clear) state->overlay_.Clear();
            else state->overlay_.Scene(reinterpret_cast<uintptr_t>(dst));
        }
        state->graph_.trace.Transfer(reinterpret_cast<uintptr_t>(dst), reinterpret_cast<uintptr_t>(src), kind);
        if (state->scaleUrp_ && state->blit_.candidate.target) {
            const auto source = kind == graph::Kind::Copy && src ? EffectSerial(src, false) : 0;
            state->blit_.Write(EffectSerial(dst, false), source);
        }
        TouchTexture(state->effects_.drawn, state->effects_.drawnCount, kEffectTextures, dst);
    }
}

template<int Body> struct HookCopyResource
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11Resource* dst, ID3D11Resource* src)
    {
        NoteTransfer(c, dst, src, graph::Kind::Copy);
        Passing passing;
        Original<decltype(&Run), kCopyResource, Body>()(c, dst, src);
    }
};
template<int Body> struct HookCopyRegion
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11Resource* dst, UINT sub, UINT x, UINT y, UINT z, ID3D11Resource* src,
        UINT from, const D3D11_BOX* box)
    {
        if (!sub) NoteTransfer(c, dst, src, (!from && !x && !y && !z && !box) ? graph::Kind::Copy : graph::Kind::Clear);
        Passing passing;
        Original<decltype(&Run), kCopyRegion, Body>()(c, dst, sub, x, y, z, src, from, box);
    }
};
template<int Body> struct HookResolve
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11Resource* dst, UINT sub, ID3D11Resource* src, UINT from, DXGI_FORMAT format)
    {
        if (!sub && !from) NoteTransfer(c, dst, src, graph::Kind::Resolve);
        Passing passing;
        Original<decltype(&Run), kResolve, Body>()(c, dst, sub, src, from, format);
    }
};

template<int Body> struct HookDraw
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, UINT start)
    {
        if (SkipDraw(c) || LeaveOutEffect(c, count, 1)) return;
        // Not counted for the scene's depth: it is no part of what the offset moved.
        const bool held = HoldJitter(c, count, 1);
        const ScaleBinding scale(c, count, 1);
        if (!held) CountDraw(c,count);
        {
            Passing passing;
            Original<DrawFn, kDraw, Body>()(c, count, start);
        }
        if (held) ReleaseJitter();
    }
};
template<int Body> struct HookDrawIndexed
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, UINT start, INT base)
    {
        if (SkipDraw(c) || LeaveOutEffect(c, count, 1)) return;
        const bool held = HoldJitter(c, count, 1);
        const ScaleBinding scale(c, count, 1);
        if (!held) CountDraw(c,count);
        {
            Passing passing;
            Original<DrawIndexedFn, kDrawIndexed, Body>()(c, count, start, base);
        }
        if (held) ReleaseJitter();
    }
};
template<int Body> struct HookDrawInstanced
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, UINT instances, UINT start, UINT firstInstance)
    {
        if (SkipDraw(c) || LeaveOutEffect(c, count, instances)) return;
        const bool held = HoldJitter(c, count, instances);
        const ScaleBinding scale(c, count, instances);
        if (!held) CountDraw(c,count,instances);
        {
            Passing passing;
            Original<DrawInstancedFn, kDrawInstanced, Body>()(c, count, instances, start, firstInstance);
        }
        if (held) ReleaseJitter();
    }
};
template<int Body> struct HookDrawIndexedInstanced
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, UINT instances, UINT start, INT base, UINT firstInstance)
    {
        if (SkipDraw(c) || LeaveOutEffect(c, count, instances)) return;
        const bool held = HoldJitter(c, count, instances);
        const ScaleBinding scale(c, count, instances);
        if (!held) CountDraw(c,count,instances);
        {
            Passing passing;
            Original<DrawIndexedInstancedFn, kDrawIndexedInstanced, Body>()(c, count, instances, start, base, firstInstance);
        }
        if (held) ReleaseJitter();
    }
};
template<int Body> struct HookDrawAuto
{
    static void STDMETHODCALLTYPE Run(C* c)
    {
        if (SkipDraw(c)) return;
        CountDraw(c);
        Passing passing;
        Original<DrawAutoFn, kDrawAuto, Body>()(c);
    }
};
template<int Body> struct HookDrawIndexedInstancedIndirect
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11Buffer* buffer, UINT offset)
    {
        if (SkipDraw(c)) return;
        CountDraw(c);
        Passing passing;
        Original<DrawIndirectFn, kDrawIndexedInstancedIndirect, Body>()(c, buffer, offset);
    }
};
template<int Body> struct HookDrawInstancedIndirect
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11Buffer* buffer, UINT offset)
    {
        if (SkipDraw(c)) return;
        CountDraw(c);
        Passing passing;
        Original<DrawIndirectFn, kDrawInstancedIndirect, Body>()(c, buffer, offset);
    }
};
// Map and Unmap (ue4view.1): what the game writes into a watched constant buffer (ViewMapped) is copied at its Unmap,
// before the mapping goes (ViewUnmapping). One atomic load per call while nothing is watched or mapped.
template<int Body> struct HookMap
{
    static HRESULT STDMETHODCALLTYPE Run(C* c, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags,
        D3D11_MAPPED_SUBRESOURCE* mapped)
    {
        HRESULT result;
        {
            Passing passing;
            result = Original<MapFn, kMap, Body>()(c, resource, subresource, type, flags, mapped);
        }
        if (type == D3D11_MAP_WRITE_DISCARD && gViewWatch.load(std::memory_order_relaxed) && SUCCEEDED(result) && resource
            && !subresource && mapped && mapped->pData && ViewContext(c)) {
            const cost::Timer timer(cost::kBuffers);
            ViewMapped(resource, mapped->pData);
        }
        return result;
    }
};
template<int Body> struct HookUnmap
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11Resource* resource, UINT subresource)
    {
        if (gViewMapped.load(std::memory_order_relaxed) && resource && !subresource && ViewContext(c)) {
            const cost::Timer timer(cost::kBuffers);
            CameraChanging(resource);
            ViewUnmapping(resource);
        }
        Passing passing;
        Original<UnmapFn, kUnmap, Body>()(c, resource, subresource);
    }
};

// ID3D11Device::CreateComputeShader. Observe declarations only after the
// runtime accepts a real shader on the attached device. Never retain the blob.
using CreateComputeFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,const void*,SIZE_T,ID3D11ClassLinkage*,ID3D11ComputeShader**);
void* gCreateCompute = nullptr;
HRESULT STDMETHODCALLTYPE ObserveCompute(ID3D11Device* device, const void* code, SIZE_T size,
    ID3D11ClassLinkage* linkage, ID3D11ComputeShader** result)
{
    const HRESULT status = reinterpret_cast<CreateComputeFn>(gCreateCompute)(device,code,size,linkage,result);
    if (SUCCEEDED(status) && result && *result && !tInside && gAttached.load(std::memory_order_acquire)
        && device == gDevice.load(std::memory_order_acquire)) {
        const DWORD saved = GetLastError();
        Inside inside;
        const auto group = shader_threads::Read(code,size);
        if (!group.Missing()) (*result)->SetPrivateData(kThreadsGuid,sizeof(group),&group);
        SetLastError(saved);
    }
    return status;
}

using CreatePixelFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,const void*,SIZE_T,ID3D11ClassLinkage*,ID3D11PixelShader**);
void* gCreatePixel = nullptr;
HRESULT STDMETHODCALLTYPE ObservePixel(ID3D11Device* device, const void* code, SIZE_T size,
    ID3D11ClassLinkage* linkage, ID3D11PixelShader** result)
{
    const HRESULT status = reinterpret_cast<CreatePixelFn>(gCreatePixel)(device,code,size,linkage,result);
    if (SUCCEEDED(status) && result && *result && !tInside && gAttached.load(std::memory_order_acquire)
        && device == gDevice.load(std::memory_order_acquire)) {
        const DWORD saved = GetLastError();
        Inside inside;
        PixelSlots slots;
        if (slots.Read(code, size)) (*result)->SetPrivateData(kPixelSlots, sizeof(slots), &slots);
        SetLastError(saved);
    }
    return status;
}

// Compute passes (alpha.25): judged as the game's temporal anti-aliasing while SetGameEffects watches. Where one takes
// its place, the observer runs the game's call itself (Pass, from under its lock: the hooks it passes see nothing).
template<int Body> struct HookDispatch
{
    struct Call
    {
        C* c;
        UINT x, y, z;
    };
    static void Pass(void* data) noexcept
    {
        const Call& call = *static_cast<const Call*>(data);
        Original<DispatchFn, kDispatch, Body>()(call.c, call.x, call.y, call.z);
    }
    static void STDMETHODCALLTYPE Run(C* c, UINT x, UINT y, UINT z)
    {
        Call call{c, x, y, z};
        if (ReplaceDispatch(c, &Pass, &call, z == 1 ? x : 0, z == 1 ? y : 0)) return;
        Passing passing;
        Original<DispatchFn, kDispatch, Body>()(c, x, y, z);
    }
};
template<int Body> struct HookDispatchIndirect
{
    struct Call
    {
        C* c;
        ID3D11Buffer* arguments;
        UINT offset;
    };
    static void Pass(void* data) noexcept
    {
        const Call& call = *static_cast<const Call*>(data);
        Original<DispatchIndirectFn, kDispatchIndirect, Body>()(call.c, call.arguments, call.offset);
    }
    static void STDMETHODCALLTYPE Run(C* c, ID3D11Buffer* arguments, UINT offset)
    {
        Call call{c, arguments, offset};
        if (ReplaceDispatch(c, &Pass, &call, 0, 0)) return;
        Passing passing;
        Original<DispatchIndirectFn, kDispatchIndirect, Body>()(c, arguments, offset);
    }
};
template<int Body> struct HookOMSetRenderTargets
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth)
    {
        ID3D11RenderTargetView* pass[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* passDepth = nullptr;
        Recorder* const recorder = DeferredRecorder(c);
        if (recorder) recorder->Bind(c, count, views, depth);
        const bool swapped = !recorder && Watching(c, gImmediate) && OnTargets(count, views, depth, pass, passDepth);
        Passing passing;
        if (swapped) Original<SetTargetsFn, kOMSetRenderTargets, Body>()(c, 1, pass, passDepth);
        else Original<SetTargetsFn, kOMSetRenderTargets, Body>()(c, count, views, depth);
    }
};
template<int Body> struct HookOMSetRenderTargetsAndUnorderedAccessViews
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth,
        UINT firstView, UINT viewCount, ID3D11UnorderedAccessView* const* unordered, const UINT* initialCounts)
    {
        // D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL changes only the unordered access views.
        ID3D11RenderTargetView* pass[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* passDepth = nullptr;
        const bool targets = count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL;
        Recorder* const recorder = targets ? DeferredRecorder(c) : nullptr;
        if (recorder) recorder->Bind(c, count, views, depth);
        const bool swapped = targets && !recorder && Watching(c, gImmediate) && OnTargets(count, views, depth, pass, passDepth);
        Passing passing;
        // Ours take slot 0 alone; the game's unordered access views keep their own first slot, past any colour view.
        if (swapped)
            Original<SetTargetsAndViewsFn, kOMSetRenderTargetsAndUnorderedAccessViews, Body>()(c, 1, pass, passDepth, firstView,
                viewCount, unordered, initialCounts);
        else
            Original<SetTargetsAndViewsFn, kOMSetRenderTargetsAndUnorderedAccessViews, Body>()(c, count, views, depth, firstView,
                viewCount, unordered, initialCounts);
    }
};
template<int Body> struct HookRSSetViewports
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, const D3D11_VIEWPORT* viewports)
    {
        // First, so that everything here takes the whole part for the game's own viewport (SetWholeParts).
        D3D11_VIEWPORT whole[kMaxViewports];
        if (const uint64_t screen = WholeScreen(c)) viewports = WholeViewports(screen, count, viewports, whole);
        // With no offset set and no redirect open the flags are the whole hook. Otherwise the call may go on from
        // OnViewports in moved or scaled form.
        if ((gJitterLive.load(std::memory_order_acquire) || gRedirectLive.load(std::memory_order_acquire)) && Watching(c, gImmediate)
            && OnViewports(count, viewports))
            return;
        Passing passing;
        Original<SetViewportsFn, kRSSetViewports, Body>()(c, count, viewports);
    }
};
template<int Body> struct HookRSGetViewports
{
    static void STDMETHODCALLTYPE Run(C* c, UINT* count, D3D11_VIEWPORT* viewports)
    {
        // How many the caller's array takes: the runtime overwrites it with how many are set.
        const UINT room = count && viewports ? *count : 0;
        {
            Passing passing;
            Original<GetViewportsFn, kRSGetViewports, Body>()(c, count, viewports);
        }
        // The game is told what it set, not where its viewports were moved to.
        if (room && (gJitterLive.load(std::memory_order_acquire) || gRedirectLive.load(std::memory_order_acquire))
            && Watching(c, gImmediate))
            OnViewportsRead(room, viewports);
    }
};
template<int Body> struct HookPSSetShaderResources
{
    static void STDMETHODCALLTYPE Run(C* c, UINT start, UINT count, ID3D11ShaderResourceView* const* views)
    {
        // With no redirect open the flag is the whole hook.
        ID3D11ShaderResourceView* pass[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
        const bool swapped = gRedirectLive.load(std::memory_order_acquire) && views && count
            && start < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT && count <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - start
            && Watching(c, gImmediate) && OnShaderReads(start, count, views, pass);
        Passing passing;
        Original<SetReadsFn, kPSSetShaderResources, Body>()(c, start, count, swapped ? pass : views);
    }
};
// mipbias.1: on every context of the device (SwapSamplers). With no bias in force the load is the whole hook.
template<int Body> struct HookPSSetSamplers
{
    static void STDMETHODCALLTYPE Run(C* c, UINT start, UINT count, ID3D11SamplerState* const* samplers)
    {
        ID3D11SamplerState* pass[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
        const int32_t centi = gMipBiasCenti.load(std::memory_order_acquire);
        const bool swapped = centi && !tInside && samplers && count && start < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT
            && count <= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - start && SwapSamplers(count, samplers, pass, centi);
        {
            Passing passing;
            Original<SetSamplersFn, kPSSetSamplers, Body>()(c, start, count, swapped ? pass : samplers);
        }
        // The context holds its own references to what it was given.
        if (swapped)
            for (UINT index = 0; index < count; ++index)
                if (pass[index] != samplers[index]) pass[index]->Release();
    }
};
template<int Body> struct HookRSSetScissorRects
{
    static void STDMETHODCALLTYPE Run(C* c, UINT count, const D3D11_RECT* rects)
    {
        D3D11_RECT whole[kMaxViewports];
        if (const uint64_t screen = WholeScreen(c)) rects = WholeScissors(screen, count, rects, whole);
        // With no redirect open the flag is the whole hook.
        if (gRedirectLive.load(std::memory_order_acquire) && Watching(c, gImmediate) && OnScissors(count, rects)) return;
        Passing passing;
        Original<SetScissorsFn, kRSSetScissorRects, Body>()(c, count, rects);
    }
};
template<int Body> struct HookClearRenderTargetView
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11RenderTargetView* view, const FLOAT* colour)
    {
        if (!tInside && view && gListVelocity.load(std::memory_order_acquire)) {
            ComPtr<ID3D11Resource> vector;
            view->GetResource(&vector);
            if (vector && vector.Get() == gListVelocity.load(std::memory_order_acquire)) {
                if (Recorder* recorder = DeferredRecorder(c)) recorder->Discard(c,vector.Get());
                else if (Watching(c,gImmediate)) {
                    Locked lock;
                    if (State* state = Live()) state->Discarded(vector.Get());
                }
            }
        }
        if ((gEffects.load(std::memory_order_relaxed) || gRedirectLive.load(std::memory_order_acquire))
            && view && Watching(c, gImmediate) && OnColourCleared(view, colour)) return;
        Passing passing;
        Original<ClearColourFn, kClearRenderTargetView, Body>()(c, view, colour);
    }
};
template<int Body> struct HookClearDepthStencilView
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil)
    {
        // Before the clear: the scene's depth is copied while it still holds the segment the clear ends. In
        // OpenRedirect's window a clear of a depth-stencil view ours stands in for is repeated on ours. A deferred
        // context's is noted for the list it records.
        Recorder* const recorder = view && (flags & D3D11_CLEAR_DEPTH) ? DeferredRecorder(c) : nullptr;
        if (recorder) recorder->ClearDepth(c, view, depth);
        else if (view && ((flags & D3D11_CLEAR_DEPTH) || gRedirectLive.load(std::memory_order_acquire)) && Watching(c, gImmediate))
            OnDepthCleared(view, flags, depth, stencil);
        Passing passing;
        Original<ClearDepthFn, kClearDepthStencilView, Body>()(c, view, flags, depth, stencil);
    }
};
template<int Body> struct HookExecuteCommandList
{
    static void STDMETHODCALLTYPE Run(C* c, ID3D11CommandList* commands, BOOL restore)
    {
        // The immediate context replays the list's notes before it runs (and nothing the list replays through these
        // hooks is observed again); a deferred context that executes a list notes it in the list it records.
        Recorder* const recorder = DeferredRecorder(c);
        const bool watching = !recorder && Watching(c, gImmediate);
        ListCapture captured;
        if (watching) OnListExecuting(commands, captured);
        else if (recorder) recorder->Executing(c, commands);
        {
            Passing passing;
            Original<ExecuteFn, kExecuteCommandList, Body>()(c, commands, restore);
        }
        if (watching) OnStateReplaced(!restore, true, &captured);
        else if (recorder) recorder->Executed(c, restore);
    }
};
template<int Body> struct HookClearState
{
    static void STDMETHODCALLTYPE Run(C* c)
    {
        if (Recorder* const recorder = DeferredRecorder(c)) recorder->Unbind(c);
        else if (Watching(c, gImmediate)) OnCleared();
        Passing passing;
        Original<ClearStateFn, kClearState, Body>()(c);
    }
};
// Hooked on deferred contexts' bodies only (the immediate context's refuses the call): the notes go to the list made.
template<int Body> struct HookFinishCommandList
{
    static HRESULT STDMETHODCALLTYPE Run(C* c, BOOL restore, ID3D11CommandList** list)
    {
        Recorder* const recorder = DeferredRecorder(c);
        HRESULT result = E_FAIL;
        {
            Passing passing;
            result = Original<FinishFn, kFinishCommandList, Body>()(c, restore, list);
        }
        if (!recorder)
        {
            LetGoDetached(c);
            return result;
        }
        recorder->Finish(c, restore, SUCCEEDED(result) && list ? *list : nullptr);
        // A context whose table shows other bodies now gets hooks on them before its next list.
        if (recorder->Shows(c)) PlaceRecordedBodies(*recorder, c);
        return result;
    }
};
template<int Body> struct HookDiscardResource
{
    static void STDMETHODCALLTYPE Run(C1* c, ID3D11Resource* resource)
    {
        Recorder* const recorder = resource ? DeferredRecorder(c, false) : nullptr;
        if (recorder) recorder->Discard(c, resource);
        else if (resource && Watching(c, gImmediate1) && OnDiscard(resource, nullptr)) return;
        Passing passing;
        Original<DiscardResourceFn, kDiscardResource, Body>()(c, resource);
    }
};
// A deferred context's discard of a view, noted as one of the view's resource.
void RecordDiscard(Recorder& recorder, C1* c, ID3D11View* view) noexcept
{
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    recorder.Discard(c, resource.Get());
}
template<int Body> struct HookDiscardView
{
    static void STDMETHODCALLTYPE Run(C1* c, ID3D11View* view)
    {
        Recorder* const recorder = view ? DeferredRecorder(c, false) : nullptr;
        if (recorder) RecordDiscard(*recorder, c, view);
        else if (view && Watching(c, gImmediate1) && OnDiscard(nullptr, view)) return;
        Passing passing;
        Original<DiscardViewFn, kDiscardView, Body>()(c, view);
    }
};
template<int Body> struct HookDiscardView1
{
    static void STDMETHODCALLTYPE Run(C1* c, ID3D11View* view, const D3D11_RECT* rects, UINT rectCount)
    {
        // Part of a view counts as all of it: an early copy costs a copy, a late one the frame's depth.
        Recorder* const recorder = view ? DeferredRecorder(c, false) : nullptr;
        if (recorder) RecordDiscard(*recorder, c, view);
        else if (view && Watching(c, gImmediate1) && OnDiscard(nullptr, view)) return;
        Passing passing;
        Original<DiscardView1Fn, kDiscardView1, Body>()(c, view, rects, rectCount);
    }
};
template<int Body> struct HookSwapDeviceContextState
{
    static void STDMETHODCALLTYPE Run(C1* c, ID3DDeviceContextState* next, ID3DDeviceContextState** previous)
    {
        const bool watching = Watching(c, gImmediate1);
        if (watching) OnStateLeaving();
        {
            Passing passing;
            Original<SwapStateFn, kSwapDeviceContextState, Body>()(c, next, previous);
        }
        if (watching) OnStateReplaced(true, false);
    }
};

struct HookEntry
{
    int index;
    void* detours[kBodies];
    void** trampolines[kBodies];
};
template<int Index, template<int> class Hook> HookEntry Entry() noexcept
{
    static_assert(kBodies == 8, "one instance of the hook, and one trampoline, for each body");
    return HookEntry{Index,
        {reinterpret_cast<void*>(&Hook<0>::Run), reinterpret_cast<void*>(&Hook<1>::Run), reinterpret_cast<void*>(&Hook<2>::Run),
            reinterpret_cast<void*>(&Hook<3>::Run), reinterpret_cast<void*>(&Hook<4>::Run), reinterpret_cast<void*>(&Hook<5>::Run),
            reinterpret_cast<void*>(&Hook<6>::Run), reinterpret_cast<void*>(&Hook<7>::Run)},
        {&gTrampoline<Index, 0>, &gTrampoline<Index, 1>, &gTrampoline<Index, 2>, &gTrampoline<Index, 3>, &gTrampoline<Index, 4>,
            &gTrampoline<Index, 5>, &gTrampoline<Index, 6>, &gTrampoline<Index, 7>}};
}

constexpr size_t kMaxHooks = 40;
struct Placed
{
    void* targets[kMaxHooks]{};
    size_t count = 0;
};

// The tables a slot is looked at in (Slot::on): the immediate context's, and deferred contexts' (d3d11list.1).
constexpr uint8_t kOnImmediate = 1u << 0, kOnDeferred = 1u << 1, kOnBoth = kOnImmediate | kOnDeferred;

// A hooked slot of the context's table and the bodies it has shown. The first body gets its hook when the hooks are
// placed, each later one where a table shows it (PlaceShownBodies). Filled under gAttachMutex before any hook runs;
// after that only under gLock.
struct Slot
{
    int index = 0;
    bool later = false;             // a slot of ID3D11DeviceContext1's table
    uint8_t on = kOnImmediate;      // whose tables it is looked at in
    uint32_t count = 0;
    void* bodies[kBodies]{};        // hooked, or looked at once and left alone
    void* seen[2]{};                // what the immediate context's, and the last deferred context's, table showed at the last look
    void* detours[kBodies]{};
    void** trampolines[kBodies]{};
};
Slot gSlots[kMaxHooks];
size_t gSlotCount = 0;
bool gSlotFullLogged = false;

// `on`: the tables the slots are looked at in from here on; the first bodies come from `table`, a deferred context's
// when `on` is kOnDeferred alone.
bool PlaceTable(void** table, const HookEntry* entries, size_t count, bool later, uint8_t on, Placed& placed) noexcept
{
    for (size_t entry = 0; entry < count; ++entry)
    {
        const HookEntry& hook = entries[entry];
        void* const target = table[hook.index];
        if (gSlotCount >= kMaxHooks) return false;
        const MH_STATUS status = MH_CreateHook(target, hook.detours[0], hook.trampolines[0]);
        if (status == MH_ERROR_ALREADY_CREATED)
        {
            // Two slots with one body: the first slot's detour serves both. A body some other part of the module
            // hooked is not ours to share.
            bool ours = false;
            for (size_t earlier = 0; earlier < placed.count; ++earlier) ours = ours || placed.targets[earlier] == target;
            if (!ours) return false;
        }
        else
        {
            if (status != MH_OK || placed.count >= kMaxHooks) return false;
            placed.targets[placed.count++] = target;
            if (MH_EnableHook(target) != MH_OK) return false;
        }
        Slot& slot = gSlots[gSlotCount++];
        slot = Slot{};
        slot.index = hook.index;
        slot.later = later;
        slot.on = on;
        slot.count = 1;
        slot.bodies[0] = slot.seen[on == kOnDeferred ? 1 : 0] = target;
        std::copy(std::begin(hook.detours), std::end(hook.detours), slot.detours);
        std::copy(std::begin(hook.trampolines), std::end(hook.trampolines), slot.trampolines);
    }
    return true;
}

bool SameModule(const void* one, const void* other) noexcept
{
    constexpr DWORD kFlags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    HMODULE first = nullptr, second = nullptr;
    return one && other && GetModuleHandleExW(kFlags, static_cast<LPCWSTR>(one), &first)
        && GetModuleHandleExW(kFlags, static_cast<LPCWSTR>(other), &second) && first && first == second;
}

// gLock held. Hooks the bodies the context's table shows that no hook is on yet. Looked at where the output merger's
// targets change and at both ends of a frame's capture, on the thread the context is used from, and once from Attach.
// `deferred`: the context is a deferred one (d3d11list.1), looked at once from Attach (ours), when a hook first sees
// one of the game's, and when one's table shows other bodies at a FinishCommandList (Recorder::Shows); only the slots
// deferred contexts' calls are noted from are looked at then. It makes no call on the context. Only a body of the
// module the slot's first one is in is taken: an entry another tool wrote into the table calls on into the runtime's
// bodies anyway.
void PlaceShownBodies(ID3D11DeviceContext* context, ID3D11DeviceContext1* context1, bool deferred) noexcept
{
    void** const tables[2] = {context ? *reinterpret_cast<void***>(context) : nullptr,
        context1 ? *reinterpret_cast<void***>(context1) : nullptr};
    const uint8_t on = deferred ? kOnDeferred : kOnImmediate;
    const int look = deferred ? 1 : 0;
    unsigned queued = 0, refused = 0;
    bool full = false;
    for (size_t entry = 0; entry < gSlotCount; ++entry)
    {
        Slot& slot = gSlots[entry];
        if (!(slot.on & on)) continue;
        void** const table = tables[slot.later ? 1 : 0];
        if (!table) continue;
        void* const now = table[slot.index];
        if (now == slot.seen[look]) continue;     // nearly every look ends here
        slot.seen[look] = now;
        bool known = !now;
        for (uint32_t body = 0; body < slot.count; ++body) known = known || slot.bodies[body] == now;
        if (known) continue;
        if (slot.count >= uint32_t(kBodies))
        {
            full = true;
            continue;
        }
        // Whatever comes of it, the body is known from here on: one that takes no hook is not tried at every look.
        const uint32_t body = slot.count++;
        slot.bodies[body] = now;
        if (SameModule(now, slot.bodies[0]) && MH_CreateHook(now, slot.detours[body], slot.trampolines[body]) == MH_OK
            && MH_QueueEnableHook(now) == MH_OK)
            ++queued;
        else ++refused;
    }
    // One stop of the process's other threads for all of them.
    if (queued && MH_ApplyQueued() != MH_OK)
    {
        refused += queued;
        queued = 0;
    }
    if (queued || refused)
        LogLine(L"function bodies %ls table had not shown before: %u hooked, %u left alone",
            deferred ? L"a deferred context's" : L"the context's", queued, refused);
    if (full && !gSlotFullLogged)
    {
        gSlotFullLogged = true;
        LogLine(L"a function of the context shows more bodies than it has hooks; calls through the others are not observed");
    }
}

// For LogDrawDiagnosis: the module the context's table points `index` at now, and whether a hook of ours is on that
// body ("known": a hook was put on it, in the module of the slot's first body), it is another module's and was left
// alone ("foreign"), or the slot never showed it ("unseen"). gLock held.
void DescribeShownBody(ID3D11DeviceContext* context, int index, char* text, size_t count) noexcept
{
    snprintf(text, count, "-");
    if (!context || !text || !count) return;
    void* const now = (*reinterpret_cast<void***>(context))[index];
    const char* state = "unseen";
    for (size_t entry = 0; entry < gSlotCount; ++entry)
    {
        const Slot& slot = gSlots[entry];
        if (slot.later || slot.index != index || !(slot.on & kOnImmediate)) continue;
        for (uint32_t body = 0; body < slot.count; ++body)
            if (slot.bodies[body] == now) state = body == 0 || SameModule(now, slot.bodies[0]) ? "known" : "foreign";
    }
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH]{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(now), &module) || !module || !GetModuleFileNameW(module, name, MAX_PATH))
    {
        snprintf(text, count, "%p (no module) %s", now, state);
        return;
    }
    const wchar_t* const leaf = wcsrchr(name, L'\\');
    snprintf(text, count, "%ls+0x%llX %s", leaf ? leaf + 1 : name,
        static_cast<unsigned long long>(static_cast<const char*>(now) - reinterpret_cast<const char*>(module)), state);
}

// While no scene depth is picked: where the game's draws went since the last line (an engine whose depth is never
// found says here whether the hooks saw its draws, what was bound for them, and why a depth target was turned down),
// and which module each of the three busiest functions of the context's table runs through now.
void State::LogDrawDiagnosis() noexcept
{
    DrawDiagnosis& d = diagnosis_;
    const ULONGLONG now = GetTickCount64();
    if (d.lines >= kMaxDiagnosisLines || (d.lastMs && now - d.lastMs < kDiagnosisMs)) return;
    const bool first = !d.lastMs;
    d.lastMs = now ? now : 1;
    if (first || tracking_.mainDepth >= 0)
    {
        // The totals start from here (and a picked depth needs no account).
        d.lastAll = gDiagnosedDraws.load(std::memory_order_relaxed);
        d.lastOther = gDiagnosedOther.load(std::memory_order_relaxed);
        d.lastCounted = d.counted;
        d.lastWritten = d.written;
        d.lastReadOnly = d.readOnly;
        d.lastUntracked = d.untracked;
        d.lastNoDepth = d.noDepth;
        d.lastBinds = d.binds;
        d.lastRejected = d.rejected;
        d.lastFrame = frame_;
        d.lastLists = d.lists;
        d.lastReplayed = d.replayed;
        d.lastReplayedDraws = d.replayedDraws;
        d.lastInList = d.inList;
        return;
    }
    ++d.lines;
    const uint64_t all = gDiagnosedDraws.load(std::memory_order_relaxed), other = gDiagnosedOther.load(std::memory_order_relaxed);
    char format[24]{}, draw[64]{}, indexed[64]{}, targets[64]{};
    FormatText(d.rejectedFormat, format, sizeof(format));
    DescribeShownBody(immediate_.Get(), kDraw, draw, sizeof(draw));
    DescribeShownBody(immediate_.Get(), kDrawIndexed, indexed, sizeof(indexed));
    DescribeShownBody(immediate_.Get(), kOMSetRenderTargets, targets, sizeof(targets));
    // About 480 characters with d3d11.dll's names, inside LogLine's 768. "lists": command lists executed, of them
    // replayed, the draws their notes held, and depth copies a list drew and ended itself (d3d11list.1). The frame's
    // draws ("in frame") count the replayed ones; "draws" are the immediate context's own.
    LogLine(L"no scene depth, %llu frames: draws %llu (other contexts %llu), in frame %llu = depth written %llu, read-only "
        L"%llu, turned down %llu, none %llu | OM calls %llu | lists %llu, replayed %llu, their draws %llu, in_list %llu | "
        L"turned down %llu, last %ux%u %hs x%u %hs | out %ux%u | Draw %hs | DrawIndexed %hs | OMSet %hs | deferred %hs",
        static_cast<unsigned long long>(frame_ - d.lastFrame), static_cast<unsigned long long>(all - d.lastAll),
        static_cast<unsigned long long>(other - d.lastOther), static_cast<unsigned long long>(d.counted - d.lastCounted),
        static_cast<unsigned long long>(d.written - d.lastWritten), static_cast<unsigned long long>(d.readOnly - d.lastReadOnly),
        static_cast<unsigned long long>(d.untracked - d.lastUntracked), static_cast<unsigned long long>(d.noDepth - d.lastNoDepth),
        static_cast<unsigned long long>(d.binds - d.lastBinds), static_cast<unsigned long long>(d.lists - d.lastLists),
        static_cast<unsigned long long>(d.replayed - d.lastReplayed),
        static_cast<unsigned long long>(d.replayedDraws - d.lastReplayedDraws), static_cast<unsigned long long>(d.inList - d.lastInList),
        static_cast<unsigned long long>(d.rejected - d.lastRejected), d.rejectedWidth, d.rejectedHeight, format, d.rejectedSamples,
        d.rejectedWhy, outputWidth_, outputHeight_, draw, indexed, targets,
        gDeferredHooked.load(std::memory_order_relaxed) ? "followed" : "not_followed");
    d.lastAll = all;
    d.lastOther = other;
    d.lastCounted = d.counted;
    d.lastWritten = d.written;
    d.lastReadOnly = d.readOnly;
    d.lastUntracked = d.untracked;
    d.lastNoDepth = d.noDepth;
    d.lastBinds = d.binds;
    d.lastRejected = d.rejected;
    d.lastFrame = frame_;
    d.lastLists = d.lists;
    d.lastReplayed = d.replayed;
    d.lastReplayedDraws = d.replayedDraws;
    d.lastInList = d.inList;
}


// Once per process. A later attach only checks that its context is the same implementation of the interface.
bool PlaceHooks(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11DeviceContext1* context1) noexcept
{
    void** const table = *reinterpret_cast<void***>(context);
    if (gHooksPlaced)
    {
        // Function bodies in another module are another implementation. Bodies of the same one that no hook is on
        // yet (a device at another feature level has some) get theirs from PlaceShownBodies.
        if (SameModule(table[kOMSetRenderTargets], gHookedBody)) return true;
        Refuse(kRefusedImplementation, L"this context runs other function bodies than the ones already hooked");
        return false;
    }
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED)
    {
        Refuse(kRefusedHooks, L"the hook library did not initialize");
        return false;
    }
    // The slots deferred contexts' calls are noted from (kRecordedSlots) are looked at in their tables too; the others
    // are the immediate context's alone.
    const HookEntry shared[] = {
        Entry<kDraw, HookDraw>(), Entry<kDrawIndexed, HookDrawIndexed>(), Entry<kDrawInstanced, HookDrawInstanced>(),
        Entry<kDrawIndexedInstanced, HookDrawIndexedInstanced>(), Entry<kDrawAuto, HookDrawAuto>(),
        Entry<kDrawIndexedInstancedIndirect, HookDrawIndexedInstancedIndirect>(),
        Entry<kDrawInstancedIndirect, HookDrawInstancedIndirect>(), Entry<kOMSetRenderTargets, HookOMSetRenderTargets>(),
        Entry<kOMSetRenderTargetsAndUnorderedAccessViews, HookOMSetRenderTargetsAndUnorderedAccessViews>(),
        Entry<kClearDepthStencilView, HookClearDepthStencilView>(), Entry<kExecuteCommandList, HookExecuteCommandList>(),
        Entry<kClearRenderTargetView, HookClearRenderTargetView>(), Entry<kClearState, HookClearState>(),
    };
    const HookEntry immediateOnly[] = {
        Entry<kRSSetViewports, HookRSSetViewports>(), Entry<kRSGetViewports, HookRSGetViewports>(),
        Entry<kRSSetScissorRects, HookRSSetScissorRects>(),
        Entry<kPSSetShaderResources, HookPSSetShaderResources>(), Entry<kDispatch, HookDispatch>(),
        Entry<kDispatchIndirect, HookDispatchIndirect>(), Entry<kMap, HookMap>(), Entry<kUnmap, HookUnmap>(),
        Entry<kCopyResource, HookCopyResource>(), Entry<kCopyRegion, HookCopyRegion>(), Entry<kResolve, HookResolve>(),
    };
    const HookEntry sharedLater[] = {
        Entry<kDiscardResource, HookDiscardResource>(), Entry<kDiscardView, HookDiscardView>(),
        Entry<kDiscardView1, HookDiscardView1>(),
    };
    const HookEntry immediateLater[] = {Entry<kSwapDeviceContextState, HookSwapDeviceContextState>()};
    Placed placed;
    gSlotCount = 0;
    bool done = PlaceTable(table, shared, std::size(shared), false, kOnBoth, placed)
        && PlaceTable(table, immediateOnly, std::size(immediateOnly), false, kOnImmediate, placed);
    // A context without ID3D11DeviceContext1 has no discards to miss.
    if (done && context1)
    {
        void** const table1 = *reinterpret_cast<void***>(context1);
        done = PlaceTable(table1, sharedLater, std::size(sharedLater), true, kOnBoth, placed)
            && PlaceTable(table1, immediateLater, std::size(immediateLater), true, kOnImmediate, placed);
    }
    if (!done)
    {
        for (size_t entry = 0; entry < placed.count; ++entry)
        {
            MH_DisableHook(placed.targets[entry]);
            MH_RemoveHook(placed.targets[entry]);
        }
        gSlotCount = 0;
        Refuse(kRefusedHooks, L"hooks could not be placed on the context's functions; nothing is observed");
        return false;
    }
    gHooksPlaced = true;
    gHookedBody = table[kOMSetRenderTargets];
    // mipbias.1: the pixel shader's sampler binds, on the immediate context's and deferred contexts' bodies like the
    // shared slots, but placed on their own: the observer works without them (the game's textures keep their bias). A
    // body another slot's hook is on already is not shared.
    {
        const HookEntry samplers[] = {Entry<kPSSetSamplers, HookPSSetSamplers>()};
        Placed own;
        const size_t before = gSlotCount;
        if (PlaceTable(table, samplers, std::size(samplers), false, kOnBoth, own))
            gSamplersHooked.store(true, std::memory_order_release);
        else
        {
            for (size_t entry = 0; entry < own.count; ++entry)
            {
                MH_DisableHook(own.targets[entry]);
                MH_RemoveHook(own.targets[entry]);
            }
            gSlotCount = before;
            LogLine(L"mip bias: the pixel shader's sampler binds could not be hooked; the game's textures keep their bias");
        }
    }
    // Optional observation on the native implementation only. A pre-existing
    // owner or an unsupported method leaves the other observers intact.
    void* const createCompute = (*reinterpret_cast<void***>(device))[18];
    if (SameModule(createCompute,gHookedBody)
        && MH_CreateHook(createCompute,reinterpret_cast<void*>(&ObserveCompute),&gCreateCompute) == MH_OK
        && MH_EnableHook(createCompute) != MH_OK) {
        MH_RemoveHook(createCompute);
        gCreateCompute = nullptr;
    }
    // Texture declarations are only used by Unity. The WARP fixture
    // supplies the same rendering sequence without loading the engine.
#if !defined(MFG_SCENEFEED_TESTING)
    if (GetModuleHandleW(L"UnityPlayer.dll"))
#endif
    {
        void* const createPixel = (*reinterpret_cast<void***>(device))[15];
        if (SameModule(createPixel,gHookedBody)
            && MH_CreateHook(createPixel,reinterpret_cast<void*>(&ObservePixel),&gCreatePixel) == MH_OK
            && MH_EnableHook(createPixel) != MH_OK) {
            MH_RemoveHook(createPixel);
            gCreatePixel = nullptr;
        }
    }
    LogLine(L"hooks placed: %u functions, discards %ls", unsigned(placed.count), context1 ? L"observed" : L"not available");
    return true;
}

// gAttachMutex held, and gLock (the hooks may run). The deferred contexts' own bodies, from a deferred context of the
// attached device (d3d11list.1): FinishCommandList's once per process, from that context's table (the immediate
// context's is another function, which refuses the call), then those of the shared slots it shows (PlaceShownBodies).
// False: deferred contexts are not followed (logged once); the immediate context's own calls are observed all the same.
bool PlaceDeferredHooks(ID3D11DeviceContext* deferred, ID3D11DeviceContext1* deferred1) noexcept
{
    static bool refusedLogged = false;
    if (!deferred) return false;
    if (!gDeferredHooked.load(std::memory_order_acquire))
    {
        const HookEntry only[] = {Entry<kFinishCommandList, HookFinishCommandList>()};
        const size_t before = gSlotCount;
        Placed placed;
        if (!PlaceTable(*reinterpret_cast<void***>(deferred), only, std::size(only), false, kOnDeferred, placed))
        {
            for (size_t entry = 0; entry < placed.count; ++entry)
            {
                MH_DisableHook(placed.targets[entry]);
                MH_RemoveHook(placed.targets[entry]);
            }
            gSlotCount = before;
            if (!refusedLogged)
            {
                refusedLogged = true;
                LogLine(L"deferred contexts are not followed: no hook could be placed on their FinishCommandList");
            }
            return false;
        }
    }
    PlaceShownBodies(deferred, deferred1, true);
    if (!gDeferredHooked.exchange(true, std::memory_order_acq_rel)) LogLine(L"deferred contexts are followed: their lists are replayed where they run");
    return true;
}

// Each device creates its own depth converter from immutable bytecode.
uint32_t MakeConvertShader(ID3D11Device* device, ComPtr<ID3D11ComputeShader>& shader, bool multisample = false) noexcept
{
    const auto& code = multisample ? dxbc::DepthMSCS : dxbc::DepthCS;
    return SUCCEEDED(device->CreateComputeShader(code.pShaderBytecode, code.BytecodeLength, nullptr, &shader))
        && shader ? 0 : kSkipShader;
}

// gAttachMutex held.
void DetachHeld() noexcept
{
    gWatchScale.store(false, std::memory_order_release);
    gSeparateTaaOutput.store(false, std::memory_order_release);
    gSeparateTaaScaled.store(false, std::memory_order_release);
    gAttached.store(false, std::memory_order_release);
    // mipbias.1: the game's samplers go on as they are until the feed sets a bias again. Twins stay with their samplers.
    gMipBiasCenti.store(0, std::memory_order_release);
    Locked lock;
    State* const state = Live();
    if (!state) return;
    gImmediate.store(nullptr, std::memory_order_release);
    gImmediate1.store(nullptr, std::memory_order_release);
    gDevice.store(nullptr, std::memory_order_release);
    gPendingDraws.store(0, std::memory_order_relaxed);
    gOtherCalls.store(0, std::memory_order_relaxed);
    state->Release();
}
}

bool Attach(ID3D11Device* device, ID3D11DeviceContext* immediate, uint32_t width, uint32_t height) noexcept
try
{
    if (!device || !immediate || !width || !height) return false;
    std::lock_guard attach(gAttachMutex);
    DetachHeld();   // one at a time: a new context replaces the one observed
    for (const wchar_t* name : census_policy::kAntiCheatModules)
        if (GetModuleHandleW(name))
        {
            Refuse(kRefusedAntiCheat, L"anti-cheat is running in this process");
            return false;
        }

    ComPtr<ID3D11Device> nativeDevice = device;
    ComPtr<ID3D11DeviceContext> nativeContext = immediate;
#if !defined(MFG_SCENEFEED_TESTING)
    // A ReShade-style wrapper's own context would hide the native function bodies from the hooks, and the bodies
    // receive the native context, which is what the hooks compare against.
    ComPtr<ID3D11DeviceContext> unwrapped;
    if (single_overlay::native::Unwrap(immediate, unwrapped) && unwrapped && unwrapped.Get() != immediate)
    {
        nativeContext = unwrapped;
        nativeDevice.Reset();
        nativeContext->GetDevice(&nativeDevice);
        if (!nativeDevice) nativeDevice = device;
    }
#endif
    if (nativeContext->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
    {
        Refuse(kRefusedContext, L"the context is not a device's immediate context");
        return false;
    }
    ComPtr<ID3D11DeviceContext1> context1;
    if (FAILED(nativeContext.As(&context1))) context1.Reset();
    if (!PlaceHooks(nativeDevice.Get(), nativeContext.Get(), context1.Get())) return false;

    {
        ComPtr<ID3D11Texture2D> probe;
        HANDLE handle = nullptr;
        if (!CreateShared(nativeDevice.Get(), 16, 16, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                probe, handle)
            && !CreateShared(nativeDevice.Get(), 16, 16, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, probe, handle))
        {
            Refuse(kRefusedSharing, L"the device shares no texture by NT handle");
            return false;
        }
        CloseHandle(handle);
    }

    // A deferred context of the device: its table shows the bodies the game's deferred contexts run (d3d11list.1), and
    // the depth pass is recorded on it. A single-threaded device makes none, and so has none of the game's to follow.
    ComPtr<ID3D11DeviceContext> deferred;
    if (FAILED(nativeDevice->CreateDeferredContext(0, &deferred))) deferred.Reset();
    ComPtr<ID3D11DeviceContext1> deferred1;
    if (deferred && FAILED(deferred.As(&deferred1))) deferred1.Reset();
    // The deferred contexts' recorders, once per process (never freed).
    if (!gRecorders.load(std::memory_order_acquire)) gRecorders.store(new (std::nothrow) Recorder[kMaxRecorders], std::memory_order_release);
    // mipbias.1: what the game's samplers were found to be, once per process (never freed: watches may call in late).
    if (!gSamplers.load(std::memory_order_acquire)) gSamplers.store(new (std::nothrow) SamplerTable(), std::memory_order_release);

    // Depth needs a compute pass, recorded on that deferred context; without one (a single-threaded device, as Unity
    // makes on Direct3D 11) the pass runs on the immediate context with what it binds put back (ConvertDepthImmediate,
    // optiinput.2). Without the pass the velocity half still runs.
    uint32_t depthBlock = 0;
    ComPtr<ID3D11ComputeShader> convert;
    ComPtr<ID3D11DeviceContext> recorder;
    if (nativeDevice->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) depthBlock = kSkipFeatureLevel;
    else depthBlock = MakeConvertShader(nativeDevice.Get(), convert);
    ComPtr<ID3D11ComputeShader> convertMs;
    if (!depthBlock) (void)MakeConvertShader(nativeDevice.Get(), convertMs, true);
    if (!depthBlock) recorder = deferred;   // null on a single-threaded device

    State* state = gState.load(std::memory_order_acquire);
    if (!state)
    {
        state = new (std::nothrow) State();
        if (!state)
        {
            Refuse(kRefusedMemory, L"out of memory");
            return false;
        }
    }
    {
        Locked lock;
        gState.store(state, std::memory_order_release);
        state->device_ = nativeDevice;
        state->immediate_ = nativeContext;
        state->immediate1_ = context1;
        state->recorder_ = recorder;
        state->convert_ = convert;
        state->convertMs_ = convertMs;
        state->depthBlock_ = depthBlock;
        state->outputWidth_ = width;
        state->outputHeight_ = height;
        state->tracking_ = Tracking{};
        state->graph_ = {};
        state->tracedFrame_ = 0;
        state->attached_ = true;
        gImmediate.store(nativeContext.Get(), std::memory_order_release);
        gImmediate1.store(context1 ? static_cast<const void*>(context1.Get()) : static_cast<const void*>(nativeContext.Get()),
            std::memory_order_release);
        // Notes made before this attach are not replayed, and recorders start again (DeferredRecorder).
        gEpoch.fetch_add(1, std::memory_order_acq_rel);
        gDevice.store(nativeDevice.Get(), std::memory_order_release);
        gPendingDraws.store(0, std::memory_order_relaxed);
        gOtherCalls.store(0, std::memory_order_relaxed);
        // A context that comes after the one the hooks were placed for may show bodies that one never did.
        PlaceShownBodies(nativeContext.Get(), context1.Get());
        if (deferred && gRecorders.load(std::memory_order_acquire)) PlaceDeferredHooks(deferred.Get(), deferred1.Get());
    }
    gAttached.store(true, std::memory_order_release);
    LogLine(L"attached %ux%u feature_level=0x%X depth=%hs deferred=%hs", width, height, unsigned(nativeDevice->GetFeatureLevel()),
        depthBlock ? SkipName(depthBlock) : recorder ? "ready" : "ready_immediate (single-threaded device)",
        gDeferredHooked.load(std::memory_order_acquire) ? "followed" : "not_followed");
    return true;
}
catch (...)
{
    return false;
}

void Detach() noexcept
try
{
    std::lock_guard attach(gAttachMutex);
    DetachHeld();
}
catch (...) {}

void Resized(uint32_t width, uint32_t height) noexcept
{
    if (!width || !height || !gAttached.load(std::memory_order_acquire)) return;
    Locked lock;
    State* const state = Live();
    if (!state || (state->outputWidth_ == width && state->outputHeight_ == height)) return;
    // Every target was judged against the old size, and the game is about to make new ones.
    gListDepth.store(nullptr, std::memory_order_release);
    gListVelocity.store(nullptr, std::memory_order_release);
    gEpoch.fetch_add(1, std::memory_order_acq_rel);
    state->overlay_.Clear();
    state->boundOutput_ = state->nextDisplay_ = 0;
    std::memset(state->displayed_,0,sizeof(state->displayed_));
    gOutputBound.store(false,std::memory_order_relaxed);
    state->outputWidth_ = width;
    state->outputHeight_ = height;
    state->blit_ = {};
    state->scaleStats_ = {};
    state->tracking_ = Tracking{};
    state->graph_ = {};
    state->tracedFrame_ = 0;
    state->primary_.copy = DepthCopy{};
    state->secondary_.copy = DepthCopy{};
    state->otherVelocityFrame_ = state->otherDepthFrame_ = state->probeVelocity_ = state->probeDepth_ = 0;
    for (auto& entry : state->redirectDepth_) entry = State::RedirectDepth{};
    state->ui_.Reset();
    state->uiWidth_ = state->uiHeight_ = 0;
    gPendingDraws.store(0, std::memory_order_relaxed);
}

bool Attached() noexcept
{
    return gAttached.load(std::memory_order_acquire);
}

bool CaptureFrame(Capture& out) noexcept
{
    out = Capture{};
    if (!gAttached.load(std::memory_order_acquire)) return false;
    Locked lock;
    State* const state = Live();
    if (!state) return false;
    PlaceShownBodies(state->immediate_.Get(), state->immediate1_.Get());
    return state->CaptureFrame(out);
}

bool OfferGameInput(const GameInput& in, const char** why) noexcept
{
    const char* reason = "not_attached";
    bool taken = false;
    if (gAttached.load(std::memory_order_acquire)) {
        Locked lock;
        State* const state = Live();
        taken = state && state->OfferGameInput(in, reason);
    }
    if (why) *why = taken ? "" : reason;
    return taken;
}

void EndFrame() noexcept
{
    if (!gAttached.load(std::memory_order_acquire)) return;
    Locked lock;
    State* const state = Live();
    if (!state) return;
    // After the frame's Present: what the table shows now is what the next frame's first calls run through.
    PlaceShownBodies(state->immediate_.Get(), state->immediate1_.Get());
    state->EndFrame();
}

void SetJitter(float x, float y) noexcept
{
    // Half a pixel or more would take the edge of a full-screen pass past the target's outermost pixel centres, and
    // a value that is no number means nothing: both turn it off, as (0, 0) does.
    const uint64_t packed = std::fabs(x) < 0.5f && std::fabs(y) < 0.5f ? PackJitter(x, y) : 0;
    // The offset first, then the flag that sends the viewport hooks to it. SettleViewports clears the flag in an
    // order that goes with this one, so the hooks never stay off while an offset is set.
    gJitter.store(packed, std::memory_order_seq_cst);
    if (packed) gJitterLive.store(true, std::memory_order_seq_cst);
}

void SetMipBias(int32_t centi) noexcept
{
    // Nothing takes a bias while detached or without the hook.
    if (!gAttached.load(std::memory_order_acquire) || !gSamplersHooked.load(std::memory_order_acquire)) centi = 0;
    const int32_t was = gMipBiasCenti.exchange(centi, std::memory_order_acq_rel);
    if (was == centi) return;
    char now[16]{}, before[16]{};
    mip_bias::CentiText(centi, now, sizeof(now));
    mip_bias::CentiText(was, before, sizeof(before));
    LogLine(L"mip bias %hs (was %hs): %ls", now, before, centi
        ? L"the pixel shader's samplers the game binds from now on go on as biased twins"
        : L"the game's samplers go on as they are");
}

bool MipBiasHooked() noexcept
{
    return gSamplersHooked.load(std::memory_order_acquire);
}

void DescribeMipBias(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    char centi[16]{};
    mip_bias::CentiText(gMipBiasCenti.load(std::memory_order_acquire), centi, sizeof(centi));
    SamplerTable* const table = gSamplers.load(std::memory_order_acquire);
    if (!table) {
        snprintf(text, count, "mip_bias=%s hooked=%d no samplers yet", centi, int(MipBiasHooked()));
        return;
    }
    using mip_bias::Verdict;
    TableShared guard(table->lock);
    const auto verdicts = [&](Verdict verdict) { return static_cast<unsigned long long>(table->verdicts[size_t(verdict)]); };
    snprintf(text, count, "mip_bias=%s hooked=%d samplers=%zu biased=%llu left: unknown_shape=%llu comparison=%llu min_max=%llu "
        "point=%llu no_mips=%llu clamped=%llu unnormalized=%llu other_device=%llu handed_back=%llu | twins=%llu failed=%llu "
        "unwatched=%llu full=%llu binds_swapped=%llu",
        centi, int(MipBiasHooked()), table->entries.size(), verdicts(Verdict::eBias), verdicts(Verdict::eUnknown),
        verdicts(Verdict::eComparison), verdicts(Verdict::eMinMax), verdicts(Verdict::ePoint), verdicts(Verdict::eNoMips),
        verdicts(Verdict::eClamped), verdicts(Verdict::eUnnormalized), static_cast<unsigned long long>(table->otherDevice),
        static_cast<unsigned long long>(table->handedBack), static_cast<unsigned long long>(table->twinsMade),
        static_cast<unsigned long long>(table->twinsFailed), static_cast<unsigned long long>(table->unwatched),
        static_cast<unsigned long long>(table->full),
        static_cast<unsigned long long>(table->swapped.load(std::memory_order_relaxed)));
}

void PresentedTexture(ID3D11Texture2D* target,Capture* present) noexcept
{
    Locked lock;
    if (State* state = Live()) {
        state->Displayed(target);
        state->OutputPresented(target,present);
        if (state->scaleUrp_) {
            const bool reached = state->blit_.Finish(target ? EffectSerial(target, true) : 0);
            if (present) present->scaleLost = !reached;
        }
    }
}

void DepthAudit(uint64_t key) noexcept
{
    Locked lock;
    if (State* state = Live())
        if (key && (state->tracking_.depthPicker.Main() == key || state->probeDepth_ == key))
            state->graph_.feedback.Depth(key,state->frame_);
}

void MotionAudit(uint64_t key, bool accepted) noexcept
{
    Locked lock;
    if (State* state = Live()) state->graph_.feedback.Observe(key, accepted, state->frame_);
}

uint64_t PassLayout() noexcept
{
    Locked lock;
    if (State* state = Live()) return state->graph_.Layout();
    return 0;
}

void SetGameEffects(bool leaveOutBlur, bool leaveOutTaa) noexcept
{
    gEffects.store(kEffectsWatch | (leaveOutBlur ? kEffectsBlur : 0u) | (leaveOutTaa ? kEffectsTaa : 0u), std::memory_order_release);
}

void SetTaaHandler(TaaHandler handler) noexcept
{
    gTaaHandler.store(handler, std::memory_order_release);
}

void NoteTaaMiss(const char* why) noexcept
{
    tTaaMiss = why;
}

void SetTaaEvent(bool on, bool requireTrace, bool separateOutput, bool separateScaled) noexcept
{
    // A disabled event must not re-enable the older copy-only TAA path for
    // generic engines while a different scene provider owns the frame.
    gRequireTrace.store(requireTrace, std::memory_order_release);
    gSeparateTaaOutput.store(on && separateOutput, std::memory_order_release);
    gSeparateTaaScaled.store(on && separateScaled, std::memory_order_release);
    gTaaEvent.store(on, std::memory_order_release);
}

void SetMotionFamily(uint32_t family) noexcept
{
    gMotionFamily.store(engine_motion::Family(family), std::memory_order_release);
}

void SetCameraOffset(CameraOffset source) noexcept { gCameraOffset.store(source, std::memory_order_release); }

void SetWholeParts(uint32_t width, uint32_t height) noexcept
{
    const uint64_t screen = width && height ? uint64_t(width) << 32 | height : 0;
    if (gWholeScreen.exchange(screen, std::memory_order_acq_rel) != screen && screen)
        LogLine(L"the scene's viewports are drawn whole from now on when they are a pixel short of a part of %ux%u", width, height);
}

void SetScaleDraw(ScaleHandler handler, uint32_t width, uint32_t height, bool urp) noexcept
{
    Locked lock;
    State* const state = Live();
    if (!state) return;
    urp = urp && handler && width && height;
    if (state->scaleUrp_ != urp || state->scaleWidth_ != width || state->scaleHeight_ != height
        || state->scaleHandler_ != handler) {
        state->blit_ = {};
        state->scaleStats_ = {};
    }
    state->scaleUrp_ = urp;
    state->scaleWidth_ = width;
    state->scaleHeight_ = height;
    state->scaleHandler_ = width && height ? handler : nullptr;
    gWatchScale.store(state->scaleHandler_ != nullptr, std::memory_order_release);
}

bool ScaleIntermediate(ID3D11Texture2D* output, ID3D11Texture2D* back) noexcept
{
    Locked lock;
    State* const state = Live();
    if (!state || !state->scaleUrp_ || !output || !back || output == back) return false;
    const auto& path = state->blit_;
    return path.attempted && path.Trusted() && path.screen == EffectSerial(back, false)
        && path.candidate.target == EffectSerial(output, false);
}

void SetViewRead(bool on) noexcept
{
    gViewRead.store(on, std::memory_order_release);
    // Off: nothing more is copied for it (the pass's next look watches again when it comes back on); Unity's camera
    // (unityview.1) may still be watched.
    if (!on) gViewWatch.store(CameraSizesWatched(), std::memory_order_release);
}

void DescribeView(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    snprintf(text, count, "unreal_view=off");
    if (!gAttached.load(std::memory_order_acquire)) return;
    uint64_t copies = 0, dropped = 0;
    AcquireSRWLockShared(&gViews.lock);
    copies = gViews.writes;
    dropped = gViews.dropped;
    ReleaseSRWLockShared(&gViews.lock);
    Locked lock;
    const State* const state = Live();
    if (!state) return;
    const auto& v = state->view_;
    snprintf(text, count,
        "unreal_view switch=%d slot=%d rows=%d/%d/%d reads=%llu cameras=%llu old=%llu never=%llu searched=%llu lost=%llu "
        "agree=%llu differ=%llu copies=%llu dropped=%llu",
        gViewRead.load(std::memory_order_relaxed) ? 1 : 0, v.slot, v.layout.projection, v.layout.jitterRow, v.layout.cameraRow,
        static_cast<unsigned long long>(v.reads), static_cast<unsigned long long>(v.cameras),
        static_cast<unsigned long long>(v.stale), static_cast<unsigned long long>(v.missing),
        static_cast<unsigned long long>(v.searches), static_cast<unsigned long long>(v.lost),
        static_cast<unsigned long long>(v.agree), static_cast<unsigned long long>(v.differ),
        static_cast<unsigned long long>(copies), static_cast<unsigned long long>(dropped));
}

void SetCameraTrusted(bool trusted) noexcept
{
    gCameraTrusted.store(trusted, std::memory_order_release);
}

void SetCameraRead(bool on) noexcept
{
    if (gCameraRead.exchange(on, std::memory_order_acq_rel) == on) return;
    if (on) {
        // A new search: the state's next look starts afresh.
        gCameraEpoch.fetch_add(1, std::memory_order_acq_rel);
        return;
    }
    // Off: nothing more is copied for it; the view buffer's watch stays where it is read.
    ForgetCameraSizes();
    bool watch = false;
    if (gViewRead.load(std::memory_order_acquire))
        for (const std::atomic<uint32_t>& size : gViewSizes) watch = watch || size.load(std::memory_order_relaxed) != 0;
    gViewWatch.store(watch, std::memory_order_release);
}

void DescribeCamera(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    snprintf(text, count, "scene_camera=off");
    if (!gAttached.load(std::memory_order_acquire)) return;
    Locked lock;
    const State* const state = Live();
    if (!state) return;
    const auto& u = state->camera_;
    snprintf(text, count,
        "scene_camera switch=%d bytes=%u offset=%u packing=%s alone=%d looks=%llu reads=%llu frames=%llu cameras=%llu several=%llu "
        "refused=%llu no_copy=%llu no_camera=%llu past_offset=%llu ties=%llu moves=%llu taa_jitter=%llu searching=%u reports=%u "
        "dumps=%u jitter=(%.3f, %.3f) fov=%.2f pixels=%.3f",
        gCameraRead.load(std::memory_order_relaxed) ? 1 : 0, u.knownBytes, u.known.offset, u.known.columns ? "columns" : "rows",
        u.owners.Alone() ? 1 : 0, static_cast<unsigned long long>(u.looks), static_cast<unsigned long long>(u.reads),
        static_cast<unsigned long long>(u.frames), static_cast<unsigned long long>(u.cameras),
        static_cast<unsigned long long>(u.several), static_cast<unsigned long long>(u.refused),
        static_cast<unsigned long long>(u.noCopy), static_cast<unsigned long long>(u.noCamera),
        static_cast<unsigned long long>(u.offsets), static_cast<unsigned long long>(u.ties),
        static_cast<unsigned long long>(u.moves), static_cast<unsigned long long>(u.taaJitters), u.searchFrames, u.reports,
        u.dumps, double(u.known.jitterX),
        double(u.known.jitterY), live_policy::CameraFovDegrees(u.known), u.known.pixelShape);
}

bool LastColourTarget(ColourTarget& out) noexcept
{
    out = ColourTarget{};
    if (!gAttached.load(std::memory_order_acquire)) return false;
    Locked lock;
    State* const state = Live();
    return state && state->LastColourTarget(out);
}

bool OpenRedirect(ID3D11Texture2D* camera, ID3D11Texture2D* upscaled, ID3D11Texture2D* target) noexcept
{
    if (!gAttached.load(std::memory_order_acquire)) return false;
    Locked lock;
    State* const state = Live();
    return state && state->OpenRedirect(camera, upscaled, target);
}

RedirectOutcome LastRedirect() noexcept
{
    RedirectOutcome out;
    if (!gAttached.load(std::memory_order_acquire)) return out;
    Locked lock;
    if (const State* const state = Live())
    {
        const auto& frame = state->redirectFrame_;
        out.opened = frame.windows != 0;
        out.failed = frame.failed != 0;
        out.binds = frame.binds;
        out.cameraBinds = frame.cameraBinds;
        out.substitutions = frame.substitutions;
        out.stretched = frame.stretched != 0;
        out.why = frame.why ? frame.why : "";
    }
    return out;
}

void CloseRedirect() noexcept
{
    if (!gAttached.load(std::memory_order_acquire)) return;
    Locked lock;
    State* const state = Live();
    if (!state) return;
    state->CloseRedirect();
    // Nor is the last drawn view kept: it may be of the back buffer, which a ResizeBuffers wants free of references.
    state->drawnColour_.Reset();
}

void DescribeRedirect(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    snprintf(text, count, "ui=detached");
    if (!gAttached.load(std::memory_order_acquire)) return;
    Locked lock;
    if (const State* const state = Live()) state->DescribeRedirect(text, count);
}

void Describe(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    text[0] = '\0';
    if (gAttached.load(std::memory_order_acquire))
    {
        Locked lock;
        if (const State* const state = Live())
        {
            state->Describe(text, count);
            return;
        }
    }
    snprintf(text, count, "d3d11 detached");
}

#if defined(MFG_SCENEFEED_TESTING)
namespace testing
{
bool RecycleEffectIdentity(ID3D11Resource* resource) noexcept
{
    Locked lock;
    return resource && EffectSerial(resource, false) != 0
        && SUCCEEDED(resource->SetPrivateData(kEffectIdentity, 0, nullptr));
}

void ForgetTone() noexcept
{
    Locked lock;
    if (State* const state = Live()) state->tone_ = State::ToneWatch{};
}

void Reset() noexcept
{
    gEffects.store(0, std::memory_order_release);
    Detach();
    Locked lock;
    if (State* const state = gState.load(std::memory_order_acquire)) state->loggedReasons_ = state->pickLogs_ = 0;
}
}
#endif
}
