// SceneFeed live, the composer (live_compose.h).
//
// Per frame, on the feed's list: one pass writes the generator's depth and motion vectors. On audited frames a
// second pass reduces the presented image to luma and a third compares it with the previous frame's at a grid of
// points, and on frames that measure the depth's orientation it sets the image's edges against the depth's (what
// the sums mean is written at the top of the shader text).
//
// The camera-motion fill (Inputs::fill): before the motion is written, FitCS and SolveCS fit the camera's motion
// from frame to frame (a ClipToPrevClip matrix) to the vectors the game did write, in three rounds that drop what
// moves of itself; JudgeCS and DecideCS check it against how the picture changed since the frame before; and the
// compose pass writes the fitted motion where the game wrote none (see the shader text). Its counts come back
// through CollectFill.
//
// The picture camera (floor.1, Inputs::motion ePicture): with no vectors of the game's to fit, CoarseCS and FlowCS
// measure how the picture itself moved since the frame before at a grid of places, the same fit, judgement and
// decision run on those, and the compose pass writes the fitted motion on every texel. With no vectors nothing says
// what the camera carries (the interface, a weapon in hand), so StayCS keeps marks of what the picture shows staying
// put on the screen while the camera moves (staymask.1), and the compose pass leaves those places at zero.
//
// A block of descriptors and upload constants can be rewritten only after its last submission
// completes. The caller retains ownership of the captures and the presentation image.
#include "live_compose.h"
#include "d3d12_fence.h"
#include "single_module.h"
#include "scene_feed_dxbc/compose.h"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <new>
#include <utility>
#include <vector>
#include "shaders/compose_layout.hlsli"

using Microsoft::WRL::ComPtr;

namespace scene_feed::compose
{
namespace
{
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_R32_FLOAT;
constexpr DXGI_FORMAT kMotionFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr DXGI_FORMAT kLumaFormat = DXGI_FORMAT_R8_UNORM;
// The picture camera's coarse luma: means of many luma texels, kept finer than 8 bits.
constexpr DXGI_FORMAT kCoarseFormat = DXGI_FORMAT_R32_FLOAT;
// The state the outputs and the two luma textures rest in.
constexpr D3D12_RESOURCE_STATES kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
// FeedFrame promises its textures untouched for the two frames after it.
constexpr uint32_t kRing = 3;
constexpr uint32_t kBlocks = 32;
constexpr uint32_t kViews = 9, kUnordered = 9, kBlockDescriptors = kViews + kUnordered;
constexpr uint32_t kConstantsBytes = 1280; // one block's constants; constant buffers start on multiples of 256
constexpr size_t kReadbacks = 8;
// samples, noData, still, varied; the depth orientation's edges and steps, as stored and mirrored; then one sum
// per hypothesis.
constexpr uint32_t kHypothesisWord = HYPOTHESIS_WORD;
constexpr uint32_t kSumWords = SUM_WORDS / 2u;
constexpr uint32_t kSumBytes = kSumWords * 4;
// Two independent sums share one fenced readback. Only the first half
// contributes to the active decode, fill and output pipeline.
constexpr uint64_t kBufferBytes = 512;
static_assert(2 * kSumBytes <= kBufferBytes);
// The audit's sums are 32-bit. A sample point adds at most 255 to `still` and to each hypothesis' sum, and the grid
// is spaced out until it has at most kMaxAuditSamples points: 65,536 x 255 = 16,711,680, against the 4,294,967,295
// a sum can hold. (A thread's own sums over its kAuditBlock x kAuditBlock = 64 points reach 16,320.) At 3840x2160
// the luma is 1920x1080 and the grid 320x180 = 57,600 points, six luma texels apart; at 1920x1080 it is 240x135 =
// 32,400 points, kAuditStride apart.
constexpr uint32_t kMaxAuditSamples = 65536;
static_assert(uint64_t(kMaxAuditSamples) * 255 <= UINT32_MAX);
constexpr uint32_t kMaxSide = 16384;
// Textures replaced by a size change are released this many submitted frames later: the seat may still read them
// for the two frames FeedFrame promises.
constexpr uint64_t kRetireFrames = 4;
constexpr DWORD kDrainMs = 1000;
constexpr ULONGLONG kLogIntervalMs = 1000;
// The camera-motion fill. FitCS reads a grid of kFitColumns x kFitRows points of the output, in groups of 8 x 8, in
// kFitRounds rounds. A point adds kFitWords sums: the 66 of the normal matrix's upper triangle, the 11 of its right
// side, then the point itself, its squared miss and the length of its fitted motion (both against the round before),
// and how near it is.
constexpr uint32_t kFitColumns = FIT_COLUMNS, kFitRows = FIT_ROWS, kFitGroupsX = FIT_GROUPS_X, kFitGroups = FIT_GROUPS;
constexpr uint32_t kFitRounds = FIT_ROUNDS, kFitWords = FIT_WORDS;
static_assert(kFitColumns % 8 == 0 && kFitRows % 8 == 0 && kFitWords == 66 + 11 + 4);
// The fill's buffer, in 4-byte words: a model per round (kModelWords each: 11 coefficients, holds, points, miss,
// motion), the frame's counts from kFillCountsWord (the shader's FILL_* words), the last fit that held from
// kFillLastWord (LAST_*, kept from frame to frame), then each group's sums. The first kFillReportWords words are what
// a frame's report reads back.
constexpr uint32_t kModelWords = MODEL_WORDS, kFillCountsWord = COUNTS_WORD, kFillReportWords = LAST_WORD;
constexpr uint32_t kFillLastWord = kFillReportWords, kFitPartialsWord = PARTIALS_WORD;
// The picture camera (floor.1). FlowCS measures the picture's own motion at kFlowColumns x kFlowRows places, every
// other point of the fit's grid each way, and leaves kFlowWords words a place behind the groups' sums: its motion in
// luma texels (x, y, from this frame's place to the last one's) and whether the place tells anything. The coarse luma
// it searches first is about kFlowCoarseWidth texels across, and no level under kFlowMinSide texels a side is searched.
constexpr uint32_t kFlowColumns = FLOW_COLUMNS, kFlowRows = FLOW_ROWS, kFlowWords = 3;
constexpr uint32_t kFlowWord = FLOW_WORD;
constexpr uint32_t kFlowCoarseWidth = 128, kFlowMinSide = 24;
static_assert(kFitColumns % 2 == 0 && kFitRows % 2 == 0 && kFlowColumns % 8 == 0);
// The picture's layers (flat2d.1) keep their words behind the places': the shader's LAYER_* layout.
constexpr uint32_t kLayers = LAYERS, kLayerColumns = LAYER_COLUMNS, kLayerRows = LAYER_ROWS;
constexpr uint32_t kFillWords = LAYER_END_WORD;
static_assert(LAYERS <= 15u && LAYER_WORD == kFlowWord + kFlowColumns * kFlowRows * kFlowWords && LAYER_CHOICES == 8u
    && kFlowColumns * kFlowRows < 4096u);   // a place's number has 12 bits in LayerVoteCS's count
// The report's words of theirs, past the fill's own.
constexpr uint32_t kLayersFoundWord = kFillCountsWord + 24, kLayerTexelsWord = kFillCountsWord + 25;
static_assert(kLayerTexelsWord < kFillReportWords);
constexpr uint64_t kFillBytes = uint64_t(kFillWords) * 4, kFillReportBytes = uint64_t(kFillReportWords) * 4;
// FILL_STAYED: past motionkeep.1's two (FILL_SEEN and FILL_VECTORS, 16 and 17).
constexpr uint32_t kStayedWord = kFillCountsWord + 18;
static_assert(kStayedWord < kLayersFoundWord);
constexpr size_t kFillReadbacks = 4;
// The marks of what stays put on the screen (StayCS) are carried on over a gap of up to this many frames without them.
constexpr uint64_t kStayFrames = 30;
// FeedFrame::camera: the newest fit that came back serves frames up to this many frames after its own (the readbacks
// above bring it back two or three frames late), and only while the fill runs on without a break.
constexpr uint64_t kCameraFitFrames = 4;
// JudgeCS's grid over the luma.
constexpr uint32_t kJudgeColumns = JUDGE_COLUMNS, kJudgeRows = JUDGE_ROWS;
static_assert(live_policy::kAuditBlock == AUDIT_BLOCK && live_policy::kMaxHypotheses == MAX_HYPOTHESES
    && live_policy::kOrientEdgeShare == ORIENT_EDGE);

// The shader's macros carry these; the orientation sums sit in words 4 to 7.
static_assert(kSumWords == kHypothesisWord + live_policy::kMaxHypotheses && kHypothesisWord == 8);
// A sample point adds at most 510 to a luma step sum (two differences of at most 255).
static_assert(uint64_t(kMaxAuditSamples) * 510 <= UINT32_MAX);

// One block of constants, as the shader's cbuffer lays it out (rows of four).
struct Constants
{
    uint32_t outputWidth, outputHeight, depthWidth, depthHeight;
    uint32_t velocityWidth, velocityHeight, lumaWidth, lumaHeight;
    uint32_t sceneDepth, sceneMotion, decodeRules, hypotheses;   // decodeRules: 1 Decode::marker, 2 Decode::curve
    uint32_t columns, rows, spacing, anyMarker;
    uint32_t depthFlipped, velocityFlipped, orient, depthReversed;
    float decode[4];
    float blankDepth, screenCopy, fitDepth, nearnessKnown;
    uint32_t fill, fillJudged, fillContinued, fillLight;   // fill: 1 on the game's vectors, 2 the picture camera
    float fillScale, cameraMotion, jitterStep[2];   // jitterStep: Inputs::jitterStep (fillTuning.zw)
    uint32_t coarseWidth, coarseHeight, coarseStep;
    uint32_t fillFlags;          // 1 Inputs::fillPicture, 2 worldNear, 4 marks of what stays put (StayCS), 8 carried on, 16 MFG Unlock: generatorReversed
    float gameCamera[12];        // three rows: the game's ClipToPrevClip's 11 coefficients (Inputs::gameCamera), and 0
    uint32_t origins[4], pictureRect[4];
    float pictureScale[4];       // [2]: luma texels to a tile of the picture's layers, 0 without them
    float hypothesis[live_policy::kMaxHypotheses][4];
    uint32_t hypothesisFlags[live_policy::kMaxHypotheses][4];
};
static_assert(sizeof(Constants) == 256 + 32 * live_policy::kMaxHypotheses && sizeof(Constants) <= kConstantsBytes
    && kConstantsBytes % 256 == 0);

// The copy of one audited frame's sums, on its way back.
struct Readback
{
    enum class State : uint8_t
    {
        eFree,
        eRecorded, // on a list that has yet to be reported as submitted
        eWaiting,  // for `fence`
    };
    ComPtr<ID3D12Resource> buffer;
    State state{State::eFree};
    uint64_t fence{};
    uint32_t hypotheses{}; // readings compared; none on a frame that only measured the depth's orientation
    uint32_t otherHypotheses = 0;
    uint64_t depthKey = 0, velocityKey = 0, otherDepthKey = 0, otherVelocityKey = 0;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t otherWidth = 0, otherHeight = 0;
    DXGI_FORMAT otherFormat = DXGI_FORMAT_UNKNOWN;
    bool measured{};       // the depth's orientation was measured
    // A fill report's frame: its number (Composer::frame_), its output texels, and whether its fit was judged against
    // the picture.
    uint64_t frame{};
    uint64_t texels{};
    bool judged{};
    bool layered{};        // the picture's layers were looked for
    uint32_t points{};     // the audit grid's sample points, with `measured`
};

// At most one line a second, however often the same thing goes wrong; the next line says how many it stood for.
struct Throttle
{
    ULONGLONG last{};
    uint32_t held{};
    bool logged{};

    bool Pass(uint32_t& heldBack) noexcept
    {
        const ULONGLONG now = GetTickCount64();
        if (logged && now - last < kLogIntervalMs)
        {
            ++held;
            return false;
        }
        heldBack = held;
        held = 0;
        last = now;
        logged = true;
        return true;
    }
};

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[900]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE compose ");
    if (prefix > 0)
        _vsnwprintf_s(line + prefix, _countof(line) - static_cast<size_t>(prefix), _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

// Orders two passes that write the same buffer.
D3D12_RESOURCE_BARRIER Ordered(ID3D12Resource* resource) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    return barrier;
}

bool MakeTexture(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, ComPtr<ID3D12Resource>& out) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kRest, nullptr, IID_PPV_ARGS(&out)));
}

bool MakeBuffer(ID3D12Device* device, uint64_t bytes, D3D12_HEAP_TYPE heapType, bool unordered, D3D12_RESOURCE_STATES state,
    ComPtr<ID3D12Resource>& out) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heapType;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = unordered ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)));
}

// A capture the passes can read: one single-sample 2D texture of the size its capture states.
// V1.8: the part read starts at the texture's origin and may be smaller than the texture (a game's own texture handed
// to its upscaler, game_inputs.h; an observer's copy is the part's size).
bool Readable(const D3D12_RESOURCE_DESC& desc, uint32_t width, uint32_t height) noexcept
{
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1
        && width && height && width <= kMaxSide && height <= kMaxSide && desc.Width >= width && desc.Height >= height
        && !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
}

// Whether a view of format `read` shows the depth plane of a texture of format `resource`.
bool DepthReadable(DXGI_FORMAT resource, DXGI_FORMAT read) noexcept
{
    switch (read)
    {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
        // A copy that already is a plain one-channel texture reads as what it is.
        return resource == read || live_policy::DepthReadFormat(resource) == read;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return live_policy::DepthReadFormat(resource) == read;
    default:
        return false;
    }
}

// The typeless family of the formats live_policy::VelocityRank knows: a view needs its texture in the same one.
DXGI_FORMAT VelocityFamily(DXGI_FORMAT format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return DXGI_FORMAT_R32G32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return DXGI_FORMAT_R8G8_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// `declared`: a texture the game handed its upscaler (V1.8): any format of the known families, as the upscaler reads it.
bool VelocityReadable(DXGI_FORMAT resource, DXGI_FORMAT view, bool declared) noexcept
{
    return (declared || live_policy::VelocityRank(view) != 0) && VelocityFamily(view) != DXGI_FORMAT_UNKNOWN
        && VelocityFamily(resource) == VelocityFamily(view);
}

// What a swap chain presents. The view takes the texture's own format; an sRGB or HDR image is read as the sampler
// returns it, since the audit only compares frames with each other.
bool ImageFormat(DXGI_FORMAT format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:   // V1.8: a game's scene colour handed to its upscaler (game_inputs.h)
        return true;
    default:
        return false;
    }
}

class Composer
{
public:
    bool Create(ID3D12Device* device, const char*& why) noexcept;
    void Destroy() noexcept;
    bool Created() const noexcept { return created_.load(std::memory_order_acquire); }
    bool Record(ID3D12GraphicsCommandList* list, const Inputs& in, live::FeedFrame& out) noexcept;
    void Submitted(ID3D12CommandQueue* queue) noexcept;
    uint32_t Collect(live_policy::AuditPair* pairs, uint32_t capacity) noexcept;
    uint32_t CollectFill(FillReport& into) noexcept;
    void ResetHistory(bool resetCamera) noexcept;
    void ForgetCamera() noexcept;

private:
    bool CreateLocked(ID3D12Device* device, const char*& why);
    bool DestroyLocked() noexcept;
    bool DrainLocked() noexcept;
    bool RecordLocked(ID3D12GraphicsCommandList* list, const Inputs& in, live::FeedFrame& out);
    bool EnsureOutputsLocked(uint32_t width, uint32_t height);
    bool EnsureScreenOutputsLocked(uint32_t width, uint32_t height);
    bool EnsureLumaLocked(uint32_t width, uint32_t height);
    bool EnsureCoarseLocked(uint32_t width, uint32_t height);
    bool EnsureStayLocked(uint32_t width, uint32_t height);
    void RetireLocked(ComPtr<ID3D12Resource>& resource);
    void DropSumsLocked() noexcept;
    void DropCameraLocked() noexcept;
    void DropFitsLocked() noexcept;
    void WriteViewsLocked(uint32_t block, ID3D12Resource* depth, DXGI_FORMAT depthRead, ID3D12Resource* velocity,
        DXGI_FORMAT velocityFormat, ID3D12Resource* image, DXGI_FORMAT imageFormat, ID3D12Resource* lumaNow,
        ID3D12Resource* lumaBefore, ID3D12Resource* depthOut, ID3D12Resource* motionOut, ID3D12Resource* depthScreen,
        ID3D12Resource* motionScreen, ID3D12Resource* coarseNow, ID3D12Resource* coarseBefore, ID3D12Resource* stayNow,
        ID3D12Resource* stayBefore) noexcept;
    bool Refuse(const char* reason) noexcept;
    bool RefuseCapture(const char* reason, const D3D12_RESOURCE_DESC& desc, uint32_t width, uint32_t height, DXGI_FORMAT view) noexcept;

    std::mutex mutex_;
    std::atomic<bool> created_{false};
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> composePipeline_, lumaPipeline_, auditPipeline_;
    ComPtr<ID3D12PipelineState> fitPipeline_, solvePipeline_, judgePipeline_, decidePipeline_, gamePipeline_;
    ComPtr<ID3D12PipelineState> coarsePipeline_, flowPipeline_;   // the picture camera (floor.1)
    ComPtr<ID3D12PipelineState> votePipeline_, takePipeline_, costPipeline_, pickPipeline_;   // its layers (flat2d.1)
    ComPtr<ID3D12PipelineState> stayPipeline_;                    // what stays put on the screen (staymask.1)
    ComPtr<ID3D12DescriptorHeap> heap_;
    uint32_t descriptorSize_{};
    ComPtr<ID3D12Resource> constants_;
    uint8_t* constantsMapped_{};
    ComPtr<ID3D12Resource> sums_;
    std::array<Readback, kReadbacks> readbacks_;
    int recorded_{-1}; // the readback this frame's list fills, until Submitted
    // The camera-motion fill: its buffer (resting in COMMON), and the readbacks of its counts.
    ComPtr<ID3D12Resource> fill_;
    std::array<Readback, kFillReadbacks> fillReadbacks_;
    int fillRecorded_{-1};
    // The other luma texture holds the frame recorded last (as history_, but ResetHistory, which is about the audit's
    // pairs, leaves it: the fill is judged on every frame).
    bool fillHistory_{};
    // The fill ran on the frame recorded last: a fit that held there may stand in for this frame's (SolveCS).
    bool fillRanLast_{};
    // The newest last-round fit that held among the reports CollectFill read, and its frame (FeedFrame::camera).
    float fit_[11]{};
    uint64_t fitFrame_{};
    bool fitKnown_{};
    ComPtr<ID3D12Fence> fence_;
    uint64_t signalled_{};
    std::array<uint64_t, kBlocks> blockFence_{};
    ComPtr<ID3D12CommandQueue> queue_; // the queue Submitted last named: Destroy waits for it

    ComPtr<ID3D12Resource> outputDepth_[kRing], outputMotion_[kRing];
    uint32_t outputWidth_{}, outputHeight_{};
    // Inputs::screenFlipped's outputs, made the first time a frame asks for them.
    ComPtr<ID3D12Resource> screenDepth_[kRing], screenMotion_[kRing];
    uint32_t screenWidth_{}, screenHeight_{};
    ComPtr<ID3D12Resource> luma_[2];
    uint32_t lumaWidth_{}, lumaHeight_{};
    uint32_t lumaNext_{}; // the luma texture the next audited frame writes; the other holds the frame before
    // The picture camera's coarse luma, in step with luma_ (the same index is this frame's): made on frames that ask
    // for the picture camera, and the other one holds the frame recorded last only when that frame made it too.
    ComPtr<ID3D12Resource> coarse_[2];
    uint32_t coarseWidth_{}, coarseHeight_{};
    bool coarseHistory_{};
    // The marks of what stays put on the screen (StayCS), a texel per luma texel, in kLumaFormat: `stayNext_` is written
    // next, and the other holds frame `stayFrame_`'s (while stayKnown_).
    ComPtr<ID3D12Resource> stay_[2];
    uint32_t stayWidth_{}, stayHeight_{}, stayNext_{};
    uint64_t stayFrame_{};
    bool stayKnown_{};
    bool history_{};      // that other texture holds the luma of the frame recorded last
    bool submitted_{true};
    uint64_t frame_{};
    // Textures a size change replaced, with the fence value they are released at.
    std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> retired_;
    Throttle refusals_, notes_;
};

Composer* TheComposer() noexcept
{
    // Never destroyed: no GPU waits or COM releases at process exit.
    static Composer* const composer = new (std::nothrow) Composer();
    return composer;
}

bool Composer::Refuse(const char* reason) noexcept
{
    uint32_t held = 0;
    if (refusals_.Pass(held))
        Log(L"record_failed reason=%hs earlier_unlogged=%u", reason, held);
    return false;
}

bool Composer::RefuseCapture(const char* reason, const D3D12_RESOURCE_DESC& desc, uint32_t width, uint32_t height,
    DXGI_FORMAT view) noexcept
{
    uint32_t held = 0;
    if (refusals_.Pass(held))
        Log(L"record_failed reason=%hs texture=%llux%u format=%u samples=%u array=%u flags=0x%X stated=%ux%u view=%u earlier_unlogged=%u",
            reason, static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<unsigned>(desc.Format),
            desc.SampleDesc.Count, static_cast<unsigned>(desc.DepthOrArraySize), static_cast<unsigned>(desc.Flags), width, height,
            static_cast<unsigned>(view), held);
    return false;
}

bool Composer::Create(ID3D12Device* device, const char*& why) noexcept
{
    why = "";
    if (!device)
    {
        why = "no_device";
        return false;
    }
    try
    {
        std::lock_guard lock(mutex_);
        if (created_.load(std::memory_order_relaxed) && device_.Get() == device)
            return true;
        if (!DestroyLocked())
        {
            why = "previous_gpu_busy";
            return false;
        }
        bool made = false;
        try
        {
            made = CreateLocked(device, why);
        }
        catch (...)
        {
            why = "create_exception";
        }
        if (!made)
        {
            DestroyLocked();
            Log(L"create_failed step=%hs", why);
            return false;
        }
        created_.store(true, std::memory_order_release);
        Log(L"created blocks=%u readbacks=%u audit_points_max=%u camera_fill_grid=%ux%u rounds=%u picture_camera_places=%ux%u shaders=embedded_dxbc",
            kBlocks, static_cast<unsigned>(kReadbacks), kMaxAuditSamples, kFitColumns, kFitRows, kFitRounds, kFlowColumns,
            kFlowRows);
        return true;
    }
    catch (...)
    {
        why = "create_exception";
        return false;
    }
}

bool Composer::CreateLocked(ID3D12Device* device, const char*& why)
{
    const HMODULE d3d12 = single_module::LoadSystemModule(L"d3d12.dll");
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (!serialize)
    {
        why = "root_serializer_unavailable";
        return false;
    }


    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kViews;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = kUnordered;
    ranges[1].OffsetInDescriptorsFromTableStart = kViews;
    D3D12_ROOT_PARAMETER parameters[3]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].Descriptor = {0, 0};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable = {2, ranges};
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[2].Constants = {1, 0, 1};   // b1: the fill's round
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 3;
    rootDesc.pParameters = parameters;
    rootDesc.NumStaticSamplers = 1;
    rootDesc.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> blob, messages;
    if (FAILED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages)) || !blob
        || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_))))
    {
        why = "root_signature";
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root_.Get();
    pipeline.CS = dxbc::ComposeCS;
    if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&composePipeline_))))
    {
        why = "pipeline_compose";
        return false;
    }
    pipeline.CS = dxbc::LumaCS;
    if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&lumaPipeline_))))
    {
        why = "pipeline_luma";
        return false;
    }
    pipeline.CS = dxbc::AuditCS;
    if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&auditPipeline_))))
    {
        why = "pipeline_audit";
        return false;
    }
    const std::pair<D3D12_SHADER_BYTECODE, ComPtr<ID3D12PipelineState>*> fills[] = {
        {dxbc::FitCS, &fitPipeline_}, {dxbc::SolveCS, &solvePipeline_}, {dxbc::JudgeCS, &judgePipeline_},
        {dxbc::DecideCS, &decidePipeline_}, {dxbc::GameCameraCS, &gamePipeline_},
        {dxbc::CoarseCS, &coarsePipeline_}, {dxbc::FlowCS, &flowPipeline_}, {dxbc::StayCS, &stayPipeline_},
        {dxbc::LayerVoteCS, &votePipeline_}, {dxbc::LayerTakeCS, &takePipeline_},
        {dxbc::LayerCostCS, &costPipeline_}, {dxbc::LayerPickCS, &pickPipeline_}};
    for (const auto& [code, out] : fills)
    {
        pipeline.CS = code;
        if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(out->ReleaseAndGetAddressOf()))))
        {
            why = "pipeline_fill";
            return false;
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 2 * kBlocks * kBlockDescriptors;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap_))))
    {
        why = "descriptor_heap";
        return false;
    }
    descriptorSize_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (!MakeBuffer(device, uint64_t(2 * kBlocks) * kConstantsBytes, D3D12_HEAP_TYPE_UPLOAD, false, D3D12_RESOURCE_STATE_GENERIC_READ,
            constants_)
        || FAILED(constants_->Map(0, &noRead, &mapped)) || !mapped)
    {
        why = "constants_buffer";
        return false;
    }
    constantsMapped_ = static_cast<uint8_t*>(mapped);

    if (!MakeBuffer(device, kBufferBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON, sums_))
    {
        why = "sums_buffer";
        return false;
    }
    for (Readback& readback : readbacks_)
        if (!MakeBuffer(device, kBufferBytes, D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST, readback.buffer))
        {
            why = "readback_buffer";
            return false;
        }
    // Made zeroed: the fill starts as "off on the frame before".
    if (!MakeBuffer(device, kFillBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON, fill_))
    {
        why = "fill_buffer";
        return false;
    }
    for (Readback& readback : fillReadbacks_)
        if (!MakeBuffer(device, kFillReportBytes, D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST, readback.buffer))
        {
            why = "fill_readback_buffer";
            return false;
        }
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
    {
        why = "fence";
        return false;
    }
    device_ = device;
    return true;
}

// Waits, for a bounded time, until the queue is past everything recorded with these objects.
bool Composer::DrainLocked() noexcept
{
    if (!queue_ || !fence_) return true;
    if (signalled_ >= UINT64_MAX - 1 || FAILED(queue_->Signal(fence_.Get(), signalled_ + 1)))
        return false;
    ++signalled_;
    if (d3d12_fence::Reached(fence_->GetCompletedValue(), signalled_)) return true;
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool idle = d3d12_fence::Wait(fence_.Get(), signalled_, event, kDrainMs);
    if (event) CloseHandle(event);
    return idle;
}

bool Composer::DestroyLocked() noexcept
{
    created_.store(false, std::memory_order_release);
    if (!DrainLocked() && device_ && SUCCEEDED(device_->GetDeviceRemovedReason()))
    {
        Log(L"waiting for outstanding GPU work, retaining composer objects");
        return false;
    }
    retired_.clear();
    for (uint32_t index = 0; index < kRing; ++index)
    {
        outputDepth_[index].Reset();
        outputMotion_[index].Reset();
        screenDepth_[index].Reset();
        screenMotion_[index].Reset();
    }
    luma_[0].Reset();
    luma_[1].Reset();
    coarse_[0].Reset();
    coarse_[1].Reset();
    stay_[0].Reset();
    stay_[1].Reset();
    for (Readback& readback : readbacks_)
        readback = Readback{};
    for (Readback& readback : fillReadbacks_)
        readback = Readback{};
    fill_.Reset();
    fitPipeline_.Reset();
    solvePipeline_.Reset();
    judgePipeline_.Reset();
    gamePipeline_.Reset();
    decidePipeline_.Reset();
    coarsePipeline_.Reset();
    flowPipeline_.Reset();
    votePipeline_.Reset();
    takePipeline_.Reset();
    costPipeline_.Reset();
    pickPipeline_.Reset();
    stayPipeline_.Reset();
    if (constants_ && constantsMapped_)
        constants_->Unmap(0, nullptr);
    constantsMapped_ = nullptr;
    constants_.Reset();
    sums_.Reset();
    heap_.Reset();
    composePipeline_.Reset();
    lumaPipeline_.Reset();
    auditPipeline_.Reset();
    root_.Reset();
    fence_.Reset();
    queue_.Reset();
    device_.Reset();
    descriptorSize_ = 0;
    outputWidth_ = outputHeight_ = lumaWidth_ = lumaHeight_ = lumaNext_ = 0;
    coarseWidth_ = coarseHeight_ = 0;
    stayWidth_ = stayHeight_ = stayNext_ = 0;
    stayFrame_ = 0;
    stayKnown_ = false;
    recorded_ = -1;
    fillRecorded_ = -1;
    signalled_ = 0;
    blockFence_ = {};
    frame_ = 0;
    history_ = false;
    fillHistory_ = false;
    coarseHistory_ = false;
    fillRanLast_ = false;
    fitKnown_ = false;
    fitFrame_ = 0;
    submitted_ = true;
    return true;
}

void Composer::Destroy() noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        const bool was = created_.load(std::memory_order_relaxed);
        if (DestroyLocked() && was)
            Log(L"destroyed");
    }
    catch (...) {}
}

void Composer::RetireLocked(ComPtr<ID3D12Resource>& resource)
{
    if (resource)
        retired_.emplace_back(signalled_ + kRetireFrames, std::move(resource));
    resource.Reset();
}

bool Composer::EnsureOutputsLocked(uint32_t width, uint32_t height)
{
    if (outputDepth_[0] && width == outputWidth_ && height == outputHeight_)
        return true;
    ComPtr<ID3D12Resource> depth[kRing], motion[kRing];
    for (uint32_t index = 0; index < kRing; ++index)
        if (!MakeTexture(device_.Get(), width, height, kDepthFormat, depth[index])
            || !MakeTexture(device_.Get(), width, height, kMotionFormat, motion[index]))
            return false;
    retired_.reserve(retired_.size() + 2 * kRing);
    for (uint32_t index = 0; index < kRing; ++index)
    {
        RetireLocked(outputDepth_[index]);
        RetireLocked(outputMotion_[index]);
        outputDepth_[index] = std::move(depth[index]);
        outputMotion_[index] = std::move(motion[index]);
    }
    outputWidth_ = width;
    outputHeight_ = height;
    Log(L"outputs %ux%u depth_format=%u motion_format=%u", width, height, static_cast<unsigned>(kDepthFormat),
        static_cast<unsigned>(kMotionFormat));
    return true;
}

bool Composer::EnsureScreenOutputsLocked(uint32_t width, uint32_t height)
{
    if (screenDepth_[0] && width == screenWidth_ && height == screenHeight_)
        return true;
    ComPtr<ID3D12Resource> depth[kRing], motion[kRing];
    for (uint32_t index = 0; index < kRing; ++index)
        if (!MakeTexture(device_.Get(), width, height, kDepthFormat, depth[index])
            || !MakeTexture(device_.Get(), width, height, kMotionFormat, motion[index]))
            return false;
    retired_.reserve(retired_.size() + 2 * kRing);
    for (uint32_t index = 0; index < kRing; ++index)
    {
        RetireLocked(screenDepth_[index]);
        RetireLocked(screenMotion_[index]);
        screenDepth_[index] = std::move(depth[index]);
        screenMotion_[index] = std::move(motion[index]);
    }
    screenWidth_ = width;
    screenHeight_ = height;
    Log(L"outputs the presented image's way up %ux%u (the image composed against is stored upside down)", width, height);
    return true;
}

bool Composer::EnsureLumaLocked(uint32_t width, uint32_t height)
{
    if (luma_[0] && width == lumaWidth_ && height == lumaHeight_)
        return true;
    ComPtr<ID3D12Resource> fresh[2];
    if (!MakeTexture(device_.Get(), width, height, kLumaFormat, fresh[0])
        || !MakeTexture(device_.Get(), width, height, kLumaFormat, fresh[1]))
        return false;
    retired_.reserve(retired_.size() + 2);
    for (uint32_t index = 0; index < 2; ++index)
    {
        RetireLocked(luma_[index]);
        luma_[index] = std::move(fresh[index]);
    }
    lumaWidth_ = width;
    lumaHeight_ = height;
    lumaNext_ = 0;
    history_ = false; // an image of another size has no previous frame
    DropCameraLocked();
    return true;
}

bool Composer::EnsureCoarseLocked(uint32_t width, uint32_t height)
{
    if (coarse_[0] && width == coarseWidth_ && height == coarseHeight_)
        return true;
    ComPtr<ID3D12Resource> fresh[2];
    if (!MakeTexture(device_.Get(), width, height, kCoarseFormat, fresh[0])
        || !MakeTexture(device_.Get(), width, height, kCoarseFormat, fresh[1]))
        return false;
    retired_.reserve(retired_.size() + 2);
    for (uint32_t index = 0; index < 2; ++index)
    {
        RetireLocked(coarse_[index]);
        coarse_[index] = std::move(fresh[index]);
    }
    coarseWidth_ = width;
    coarseHeight_ = height;
    coarseHistory_ = false;
    return true;
}

bool Composer::EnsureStayLocked(uint32_t width, uint32_t height)
{
    if (stay_[0] && width == stayWidth_ && height == stayHeight_)
        return true;
    ComPtr<ID3D12Resource> fresh[2];
    if (!MakeTexture(device_.Get(), width, height, kLumaFormat, fresh[0])
        || !MakeTexture(device_.Get(), width, height, kLumaFormat, fresh[1]))
        return false;
    retired_.reserve(retired_.size() + 2);
    for (uint32_t index = 0; index < 2; ++index)
    {
        RetireLocked(stay_[index]);
        stay_[index] = std::move(fresh[index]);
    }
    stayWidth_ = width;
    stayHeight_ = height;
    stayNext_ = 0;
    stayKnown_ = false;
    return true;
}

// Sums on their way back are from frames the caller no longer wants compared.
void Composer::DropSumsLocked() noexcept
{
    for (Readback& readback : readbacks_)
        readback.state = Readback::State::eFree;
    recorded_ = -1;
}

void Composer::WriteViewsLocked(uint32_t block, ID3D12Resource* depth, DXGI_FORMAT depthRead, ID3D12Resource* velocity,
    DXGI_FORMAT velocityFormat, ID3D12Resource* image, DXGI_FORMAT imageFormat, ID3D12Resource* lumaNow,
    ID3D12Resource* lumaBefore, ID3D12Resource* depthOut, ID3D12Resource* motionOut, ID3D12Resource* depthScreen,
    ID3D12Resource* motionScreen, ID3D12Resource* coarseNow, ID3D12Resource* coarseBefore, ID3D12Resource* stayNow,
    ID3D12Resource* stayBefore) noexcept
{
    const auto at = [&](uint32_t index) {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(block * kBlockDescriptors + index) * descriptorSize_;
        return handle;
    };
    // A slot nothing is bound to still gets a view (of no texture): every pass sees the whole table.
    const auto read = [&](uint32_t index, ID3D12Resource* resource, DXGI_FORMAT format) {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = resource ? format : kLumaFormat;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(resource, &view, at(index));
    };
    const auto write = [&](uint32_t index, ID3D12Resource* resource, DXGI_FORMAT format) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = format;
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(resource, nullptr, &view, at(kViews + index));
    };
    read(0, depth, depthRead);
    read(1, velocity, velocityFormat);
    read(2, image, imageFormat);
    read(3, lumaNow, kLumaFormat);
    read(4, lumaBefore, kLumaFormat);
    read(5, coarseNow, kCoarseFormat);       // the picture camera's; views of no texture on other frames
    read(6, coarseBefore, kCoarseFormat);
    read(7, stayBefore, kLumaFormat);        // the marks of what stays put on the screen; likewise
    read(8, stayNow, kLumaFormat);
    write(7, coarseNow, kCoarseFormat);
    write(8, stayNow, kLumaFormat);
    write(0, depthOut, kDepthFormat);
    write(1, motionOut, kMotionFormat);
    write(2, lumaNow, kLumaFormat);
    write(4, depthScreen, kDepthFormat);     // views of no texture when not asked for: the pass does not write them
    write(5, motionScreen, kMotionFormat);
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    raw.Buffer.FirstElement = block >= kBlocks ? kSumWords : 0;
    raw.Buffer.NumElements = block >= kBlocks ? kSumWords : 2 * kSumWords;
    raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(sums_.Get(), nullptr, &raw, at(kViews + 3));
    raw.Buffer.FirstElement = 0;
    raw.Buffer.NumElements = kFillWords;
    device_->CreateUnorderedAccessView(fill_.Get(), nullptr, &raw, at(kViews + 6));
}

bool Composer::RecordLocked(ID3D12GraphicsCommandList* list, const Inputs& in, live::FeedFrame& out)
{
    if (!created_.load(std::memory_order_relaxed))
        return Refuse("not_created");
    // A frame that was recorded and never reported as submitted may not have run: its sums are not waited for, and
    // its luma is nobody's previous frame.
    if (!submitted_)
    {
        if (recorded_ >= 0)
            readbacks_[static_cast<size_t>(recorded_)].state = Readback::State::eFree;
        recorded_ = -1;
        if (fillRecorded_ >= 0)
            fillReadbacks_[static_cast<size_t>(fillRecorded_)].state = Readback::State::eFree;
        fillRecorded_ = -1;
        history_ = false;
        fillHistory_ = false;
        coarseHistory_ = false;
        fillRanLast_ = false;
        stayKnown_ = false;
        submitted_ = true;
    }
    if (!list)
        return Refuse("no_list");
    const uint64_t done = fence_->GetCompletedValue();
    if (done == UINT64_MAX) return Refuse("device_removed");
    if (done < blockFence_[frame_ % kBlocks]) return Refuse("descriptors_busy");
    std::erase_if(retired_, [done](const auto& entry) { return entry.first <= done; });

    // ---- what there is to read. Everything that can fail comes before the first command.
    const live::SceneCapture* const scene = in.scene;
    // A retained allocation is useful to the observer, never a source for a later frame.
    ID3D12Resource* const depth = scene && scene->depthFresh ? scene->depth : nullptr;
    ID3D12Resource* const velocity = scene && scene->velocityFresh ? scene->velocity : nullptr;
    uint32_t width = 0, height = 0;
    if (depth)
    {
        const D3D12_RESOURCE_DESC desc = depth->GetDesc();
        if (!Readable(desc, scene->depthWidth, scene->depthHeight) || !DepthReadable(desc.Format, scene->depthRead)
            || !live_policy::ContainsRegion(desc.Width, desc.Height, scene->depthLeft, scene->depthTop, scene->depthWidth, scene->depthHeight))
            return RefuseCapture("depth_capture", desc, scene->depthWidth, scene->depthHeight, scene->depthRead);
        // One that holds nothing (flat2d.1) is measured and no more: the frame has the size of one without a depth.
        if (!in.depthEmpty)
        {
            width = scene->depthWidth;
            height = scene->depthHeight;
        }
    }
    if (velocity)
    {
        const D3D12_RESOURCE_DESC desc = velocity->GetDesc();
        if (!Readable(desc, scene->velocityWidth, scene->velocityHeight)
            || !live_policy::ContainsRegion(desc.Width, desc.Height, scene->velocityLeft, scene->velocityTop,
                scene->velocityWidth, scene->velocityHeight)
            || !VelocityReadable(desc.Format, scene->velocityFormat, scene->gameInput != 0))
            return RefuseCapture("velocity_capture", desc, scene->velocityWidth, scene->velocityHeight, scene->velocityFormat);
        if (!width)
        {
            width = scene->velocityWidth;
            height = scene->velocityHeight;
        }
    }
    D3D12_RESOURCE_DESC image{};
    if (in.color)
        image = in.color->GetDesc();
    const bool imageSized = in.color && image.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && image.Width && image.Height
        && image.Width <= kMaxSide && image.Height <= kMaxSide;
    const bool region = in.colorWidth || in.colorHeight || in.colorLeft || in.colorTop;
    const uint32_t activeWidth = region ? in.colorWidth : uint32_t(image.Width);
    const uint32_t activeHeight = region ? in.colorHeight : image.Height;
    if (region && (!imageSized || !live_policy::ContainsRegion(image.Width, image.Height, in.colorLeft, in.colorTop,
            activeWidth, activeHeight))) return Refuse("invalid_picture_region");
    if (!width)
    {
        if (!imageSized)
            return Refuse("no_size");
        width = activeWidth;
        height = activeHeight;
    }

    const bool foundDepth = depth && in.depth == live_policy::DepthMode::eScene;
    const bool sceneDepth = foundDepth && !in.depthEmpty;

    // ---- what is written
    const bool decodable = std::isfinite(in.decode.biasX) && std::isfinite(in.decode.biasY) && std::isfinite(in.decode.scaleX)
        && std::isfinite(in.decode.scaleY);
    // Vectors only from a velocity copy written for this frame. The last copy of a game that stopped rendering its
    // scene (a menu, a pause) would keep bending a picture that stands still.
    const bool sceneMotion = velocity && scene->velocityFresh && in.motion == live_policy::MotionSource::eVelocity && decodable;
    // The camera-motion fill needs this frame's vectors and depth, which end of the depth is near, and (below) the
    // image, to judge the fit against.
    const bool fillAsked = in.fill && sceneMotion && sceneDepth && scene->depthFresh && scene->reversedKnown;
    // The game's own camera this frame (ue4view.1): it stands in for the fit, and goes to the generator.
    // Not one read at the draws into a target that holds nothing (flat2d.3, Inputs::depthEmpty): it is not a scene's.
    const bool gameCamera = in.gameCamera && scene && scene->gameCameraKnown && !in.depthEmpty;
    // The picture camera (floor.1): no vectors of the game's this frame, the camera's motion solved from the picture.
    const bool pictureAsked = in.motion == live_policy::MotionSource::ePicture;

    // ---- the audit's part of the frame. What keeps it from running costs the frame nothing else: without sums
    // there is no proof, and the motion stays what the caller decided on what was proven before.
    const char* skipped = nullptr;
    bool luma = false, compare = false, measure = false;
    uint32_t lumaWidth = 1, lumaHeight = 1, columns = 0, rows = 0, hypotheses = 0;
    uint32_t spacing = live_policy::kAuditStride ? live_policy::kAuditStride : 1;
    int readback = -1;
    if (in.audit || in.orient || fillAsked || pictureAsked)
    {
        if (!imageSized)
            skipped = "no_image";
        else if (image.SampleDesc.Count != 1 || !ImageFormat(image.Format) || (image.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
            skipped = "image_format";
        else
        {
            luma = true;
            // Keep the comparison grid stable across changes to the active region in a padded target.
            lumaWidth = (std::max)(1u, static_cast<uint32_t>(image.Width) / 2);
            lumaHeight = (std::max)(1u, image.Height / 2);
        }
        // The fill alone goes without (it has nothing to be judged against), and so does the picture camera (the
        // frame keeps zero vectors), which is no news for the log.
        if (!in.audit && !in.orient)
            skipped = nullptr;
    }
    if (luma)
    {
        if (!EnsureLumaLocked(lumaWidth, lumaHeight))
            return Refuse("luma_allocation");
        while (uint64_t(lumaWidth / spacing) * (lumaHeight / spacing) > kMaxAuditSamples)
            ++spacing;
        columns = lumaWidth / spacing;
        rows = lumaHeight / spacing;
        hypotheses = in.audit && in.hypotheses ? (std::min)(in.hypothesisCount, live_policy::kMaxHypotheses) : 0;
        // Compared only against the luma of the frame recorded just before, and only with vectors written for this
        // frame: an older copy describes how an earlier frame moved.
        compare = in.audit && history_ && velocity && scene->velocityFresh && hypotheses && columns && rows;
        // The depth's orientation is measured against this frame's image alone, with the depth written for it. The
        // edge rule needs to know which end of the depth is far.
        measure = in.orient && foundDepth && scene->depthFresh && scene->reversedKnown && columns && rows;
        if (compare || measure)
        {
            for (size_t index = 0; index < readbacks_.size() && readback < 0; ++index)
                if (readbacks_[index].state == Readback::State::eFree)
                    readback = static_cast<int>(index);
            if (readback < 0)
            {
                compare = measure = false;
                skipped = "readback_busy";
            }
        }
    }
    const bool summed = compare || measure;
    // The fill runs where the image became luma, and is used only where the luma of the frame before is there to
    // judge it against (DecideCS). Its counts come back when a readback is free. The game's own camera needs no
    // judging: it is used without the image too.
    const bool fill = fillAsked && (luma || gameCamera);
    // The picture camera's coarse luma is made on every frame that asks for it and has a luma: about
    // kFlowCoarseWidth texels across, and not at all where that leaves too little to search a block in.
    uint32_t coarseStep = 1, coarseWidth = 1, coarseHeight = 1;
    bool coarse = false;
    const bool assistAsked = fill && in.fillPicture && !gameCamera;
    if ((pictureAsked || (fillAsked && in.fillPicture)) && luma)
    {
        coarseStep = (std::max)(1u, (lumaWidth + kFlowCoarseWidth - 1) / kFlowCoarseWidth);
        coarseWidth = lumaWidth / coarseStep;
        coarseHeight = lumaHeight / coarseStep;
        coarse = coarseWidth >= kFlowMinSide && coarseHeight >= kFlowMinSide && EnsureCoarseLocked(coarseWidth, coarseHeight);
    }
    // FlowCS measures the picture's motion against the frame recorded last, which has to have left both its luma and
    // its coarse luma.
    const bool flowing = coarse && fillHistory_ && coarseHistory_;
    // The picture camera runs where the flow does, or where the game handed over its own camera (which needs no
    // picture). Its first frame only makes the history, and keeps zero vectors.
    // depthmiss.1: nor does it run on a frame the depth is missing from alone, which makes the history as well.
    const bool picture = pictureAsked && !fill && !in.depthMissed && (flowing || gameCamera);
    // The fill's fit reads those places too, where the game left no vector (Inputs::fillPicture).
    const bool assisted = assistAsked && flowing;
    // A camera is solved this frame, from the game's vectors or from the picture (or the game's own is taken).
    const bool solved = fill || picture;
    // Its fit reads the scene's depth where that was written for this frame; which end of it is near has to be known
    // for the rules that tell near from far.
    const bool freshDepth = sceneDepth && scene->depthFresh;
    const bool fitDepth = fill || (picture && freshDepth);
    const bool nearnessKnown = fill || (picture && freshDepth && scene->reversedKnown);
    // Judged (and the checks that read the picture) only with this frame's luma, which the game's camera goes without.
    const bool judged = solved && luma && fillHistory_;
    // The picture's layers (flat2d.1): only where nothing else tells one part of the picture from another.
    const bool layered = in.layers && picture && !gameCamera && !freshDepth && judged;
    const uint32_t layerTile = (std::max)({LAYER_TILE, (lumaWidth + kLayerColumns - 1) / kLayerColumns,
        (lumaHeight + kLayerRows - 1) / kLayerRows});
    // The marks of what stays put on the screen (StayCS): where the game writes no vectors to say so, and the picture of
    // the frame before is there to tell. Without their textures the frame goes on without them.
    const bool marks = picture && judged && in.light && EnsureStayLocked(lumaWidth, lumaHeight);
    const bool marked = marks && stayKnown_ && frame_ - stayFrame_ <= kStayFrames;
    // The generator's camera (FeedFrame::camera): a fit that came back, while the fill ran on the frame before as well.
    // optiinput.6: on OptiScaler's route (Inputs::cameraFitFrames) the frame before alone is enough.
    const bool fillRanBefore = fillRanLast_;
    const bool fillRanOn = solved && fillRanBefore;
    int fillReadback = -1;
    for (size_t index = 0; solved && index < fillReadbacks_.size() && fillReadback < 0; ++index)
        if (fillReadbacks_[index].state == Readback::State::eFree)
            fillReadback = static_cast<int>(index);
    if (!EnsureOutputsLocked(width, height))
        return Refuse("output_allocation");
    const bool screen = in.screenFlipped;
    if (screen && !EnsureScreenOutputsLocked(width, height))
        return Refuse("output_allocation");

    const uint32_t block = static_cast<uint32_t>(frame_ % kBlocks), ring = static_cast<uint32_t>(frame_ % kRing);
    ID3D12Resource* const depthOut = outputDepth_[ring].Get();
    ID3D12Resource* const motionOut = outputMotion_[ring].Get();
    ID3D12Resource* const depthScreen = screen ? screenDepth_[ring].Get() : nullptr;
    ID3D12Resource* const motionScreen = screen ? screenMotion_[ring].Get() : nullptr;
    ID3D12Resource* const lumaNow = luma ? luma_[lumaNext_].Get() : nullptr;
    ID3D12Resource* const lumaBefore = compare || judged ? luma_[lumaNext_ ^ 1u].Get() : nullptr;
    ID3D12Resource* const coarseNow = coarse ? coarse_[lumaNext_].Get() : nullptr;
    ID3D12Resource* const coarseBefore = flowing ? coarse_[lumaNext_ ^ 1u].Get() : nullptr;
    ID3D12Resource* const stayNow = marks ? stay_[stayNext_].Get() : nullptr;
    ID3D12Resource* const stayBefore = marked ? stay_[stayNext_ ^ 1u].Get() : nullptr;
    WriteViewsLocked(block, foundDepth ? depth : nullptr, foundDepth ? scene->depthRead : DXGI_FORMAT_UNKNOWN,
        sceneMotion || compare ? velocity : nullptr, velocity ? scene->velocityFormat : DXGI_FORMAT_UNKNOWN,
        luma ? in.color : nullptr, image.Format, lumaNow, lumaBefore, depthOut, motionOut, depthScreen, motionScreen,
        coarseNow, coarseBefore, stayNow, stayBefore);

    Constants constants{};
    constants.outputWidth = width;
    constants.outputHeight = height;
    constants.depthWidth = foundDepth ? scene->depthWidth : 1;
    constants.depthHeight = foundDepth ? scene->depthHeight : 1;
    constants.velocityWidth = velocity ? scene->velocityWidth : 1;
    constants.velocityHeight = velocity ? scene->velocityHeight : 1;
    constants.lumaWidth = lumaWidth;
    constants.lumaHeight = lumaHeight;
    if (foundDepth) {
        constants.origins[0] = scene->depthLeft;
        constants.origins[1] = scene->depthTop;
    }
    if (velocity) {
        constants.origins[2] = scene->velocityLeft;
        constants.origins[3] = scene->velocityTop;
    }
    if (luma) {
        constants.pictureRect[0] = in.colorLeft;
        constants.pictureRect[1] = in.colorTop;
        constants.pictureRect[2] = activeWidth;
        constants.pictureRect[3] = activeHeight;
        constants.pictureScale[0] = 1.0f / float(image.Width);
        constants.pictureScale[1] = 1.0f / float(image.Height);
    }
    constants.pictureScale[2] = layered ? float(layerTile) : 0.0f;
    constants.sceneDepth = sceneDepth ? 1 : 0;
    constants.sceneMotion = sceneMotion ? 1 : 0;
    constants.decodeRules = (in.decode.marker ? 1u : 0u) | (in.decode.curve ? 2u : 0u);
    constants.hypotheses = compare ? hypotheses : 0;
    constants.columns = summed ? columns : 0;
    constants.rows = summed ? rows : 0;
    constants.spacing = spacing;
    constants.depthFlipped = sceneDepth && in.depthFlipped ? 1 : 0;
    constants.velocityFlipped = sceneMotion && in.decode.flipped ? 1 : 0;
    constants.orient = measure ? 1 : 0;
    // The same convention must describe the shader's far value and the generator's projection.
    // No synthetic plane may turn on sceneDepth, fitDepth, nearness or depth-based audits.
    const bool directionKnown = depth ? scene->reversedKnown : in.blankEncoding.known;
    const bool reversed = depth ? scene->reversed : in.blankEncoding.known && in.blankEncoding.reversed;
    constants.depthReversed = reversed ? 1 : 0;
    constants.blankDepth = directionKnown && reversed ? 0.0f : 1.0f;
    // Without a known direction a real depth goes as it is, and the far plane is written as the generator's.
    const bool published = in.generatorReversed < 0 ? reversed : in.generatorReversed != 0;
    const bool turnDepth = published != reversed && (directionKnown || !sceneDepth);
    constants.screenCopy = screen ? 1.0f : 0.0f;
    constants.fitDepth = fitDepth ? 1.0f : 0.0f;
    constants.nearnessKnown = nearnessKnown ? 1.0f : 0.0f;
    constants.fill = fill ? 1 : picture ? 2 : 0;
    constants.fillJudged = judged ? 1 : 0;
    constants.fillContinued = solved && fillRanLast_ ? 1 : 0;
    constants.coarseWidth = coarseWidth;
    constants.coarseHeight = coarseHeight;
    constants.coarseStep = coarseStep;
    constants.fillFlags = (assisted ? 1u : 0u) | (fill && in.worldNear ? 2u : 0u) | (marks ? 4u : 0u) | (marked ? 8u : 0u) | (turnDepth ? 16u : 0u);
    constants.fillLight = judged && in.light ? 1 : 0;
    // The fit's tolerances are pixels of a 3840-wide output, and no finer than a quarter of those.
    constants.fillScale = (std::max)(0.25f, static_cast<float>((std::max)(width, height)) / 3840.0f);
    // Where the game's vector disagrees with the camera's motion (Inputs::cameraMotion): 0 keep, 1 all, 2 judged; auto
    // (unityview.1) is settled here too, should a caller hand it over unsettled.
    constants.cameraMotion = fill
        ? static_cast<float>(static_cast<uint32_t>(live_policy::CameraMotionFor(in.cameraMotion, gameCamera))) : 0.0f;
    // The picture's own jitter step (Inputs::jitterStep): every comparison with the picture before takes it in.
    constants.jitterStep[0] = std::isfinite(in.jitterStepX) ? in.jitterStepX : 0.0f;
    constants.jitterStep[1] = std::isfinite(in.jitterStepY) ? in.jitterStepY : 0.0f;
    if (gameCamera)
        std::memcpy(constants.gameCamera, scene->gameCamera, sizeof(scene->gameCamera));
    if (sceneMotion)
    {
        // live_policy::Decode gives pixels at the velocity texture's size; the output may be another.
        constants.decode[0] = in.decode.biasX;
        constants.decode[1] = in.decode.biasY;
        constants.decode[2] = in.decode.scaleX * static_cast<float>(width) / static_cast<float>(scene->velocityWidth);
        constants.decode[3] = in.decode.scaleY * static_cast<float>(height) / static_cast<float>(scene->velocityHeight);
    }
    if (compare)
    {
        for (uint32_t index = 0; index < hypotheses; ++index)
        {
            const live_policy::Decode decode = live_policy::DecodeOf(in.hypotheses[index], scene->velocityWidth, scene->velocityHeight);
            constants.hypothesis[index][0] = decode.biasX;
            constants.hypothesis[index][1] = decode.biasY;
            constants.hypothesis[index][2] = decode.scaleX * static_cast<float>(lumaWidth) / static_cast<float>(scene->velocityWidth);
            constants.hypothesis[index][3] = decode.scaleY * static_cast<float>(lumaHeight) / static_cast<float>(scene->velocityHeight);
            constants.hypothesisFlags[index][0] = decode.marker ? 1 : 0;
            constants.hypothesisFlags[index][1] = decode.flipped ? 1 : 0;
            constants.hypothesisFlags[index][2] = decode.curve ? 1 : 0;
            if (decode.marker)
                constants.anyMarker = 1;
        }
    }
    std::memcpy(constantsMapped_ + static_cast<size_t>(block) * kConstantsBytes, &constants, sizeof(constants));

    const uint32_t otherBlock = block + kBlocks;
    const auto eligible = [&](const live::CandidateCapture& c, bool motion) {
        if (!c.texture || !c.key || c.key == (motion ? scene->velocityKey : scene->depthKey)
            || c.texture == velocity || c.texture == depth || c.texture == in.color) return false;
        const auto d = c.texture->GetDesc();
        if (!Readable(d,c.width,c.height) ||
            !live_policy::ContainsRegion(d.Width,d.Height,c.left,c.top,c.width,c.height)) return false;
        return motion ? VelocityReadable(d.Format,c.format,false) : DepthReadable(d.Format,c.format);
    };
    const bool testDepth = measure && !scene->gameInput && eligible(scene->otherDepth,false);
    const bool testVelocity = compare && !scene->gameInput && eligible(scene->otherVelocity,true);
    uint32_t otherCount = 0;
    if (testDepth || testVelocity) {
        const auto& d = scene->otherDepth;
        const auto& v = scene->otherVelocity;
        Constants other = constants;
        other.orient = testDepth ? 1u : 0u;
        other.depthReversed = d.reversed;
        other.depthWidth = testDepth ? d.width : 1;
        other.depthHeight = testDepth ? d.height : 1;
        other.velocityWidth = testVelocity ? v.width : 1;
        other.velocityHeight = testVelocity ? v.height : 1;
        other.origins[0] = testDepth ? d.left : 0;
        other.origins[1] = testDepth ? d.top : 0;
        other.origins[2] = testVelocity ? v.left : 0;
        other.origins[3] = testVelocity ? v.top : 0;
        other.anyMarker = 0;
        live_policy::Hypothesis readings[live_policy::kMaxHypotheses]{};
        other.hypotheses = otherCount = testVelocity ? live_policy::BuildHypotheses(v.format,readings) : 0;
        for (uint32_t i = 0; i < otherCount; ++i) {
            const auto decode = live_policy::DecodeOf(readings[i],v.width,v.height);
            other.hypothesis[i][0] = decode.biasX;
            other.hypothesis[i][1] = decode.biasY;
            other.hypothesis[i][2] = decode.scaleX * float(lumaWidth) / float(v.width);
            other.hypothesis[i][3] = decode.scaleY * float(lumaHeight) / float(v.height);
            other.hypothesisFlags[i][0] = decode.marker;
            other.hypothesisFlags[i][1] = decode.flipped;
            other.hypothesisFlags[i][2] = decode.curve;
            if (decode.marker) other.anyMarker = 1;
        }
        std::memcpy(constantsMapped_ + size_t(otherBlock) * kConstantsBytes, &other, sizeof(other));
        WriteViewsLocked(otherBlock, testDepth ? d.texture : nullptr,d.format, testVelocity ? v.texture : nullptr,v.format,
            nullptr,DXGI_FORMAT_UNKNOWN,lumaNow,lumaBefore,depthOut,motionOut,depthScreen,motionScreen,coarseNow,coarseBefore,
            stayNow,stayBefore);
    }

    // ---- the commands. Nothing below can fail.
    ID3D12DescriptorHeap* const heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRootConstantBufferView(0, constants_->GetGPUVirtualAddress() + static_cast<UINT64>(block) * kConstantsBytes);
    D3D12_GPU_DESCRIPTOR_HANDLE table = heap_->GetGPUDescriptorHandleForHeapStart();
    table.ptr += static_cast<UINT64>(block * kBlockDescriptors) * descriptorSize_;
    list->SetComputeRootDescriptorTable(1, table);
    list->SetComputeRoot32BitConstant(2, 0, 0);

    D3D12_RESOURCE_BARRIER barriers[4];
    // The luma first: the fill is judged against it before the motion is written.
    if (luma)
    {
        // The image goes back to the state it came in; the sums buffer is taken from and returned to COMMON, so a
        // frame never depends on what the one before left behind.
        const bool moveImage = (in.colorState & kRest) != kRest;
        uint32_t count = 0;
        barriers[count++] = Transition(lumaNow, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        barriers[count++] = Transition(sums_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (moveImage)
            barriers[count++] = Transition(in.color, in.colorState, kRest);
        list->ResourceBarrier(count, barriers);
        list->SetPipelineState(lumaPipeline_.Get());
        list->Dispatch((lumaWidth + 7) / 8, (lumaHeight + 7) / 8, 1);
        count = 0;
        barriers[count++] = Transition(lumaNow, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
        barriers[count++] = summed ? Ordered(sums_.Get())
            : Transition(sums_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (moveImage)
            barriers[count++] = Transition(in.color, kRest, in.colorState);
        list->ResourceBarrier(count, barriers);
    }

    // The picture camera's coarse luma, from the luma just made.
    if (coarse)
    {
        barriers[0] = Transition(coarseNow, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, barriers);
        list->SetPipelineState(coarsePipeline_.Get());
        list->Dispatch((coarseWidth + 7) / 8, (coarseHeight + 7) / 8, 1);
        barriers[0] = Transition(coarseNow, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
        list->ResourceBarrier(1, barriers);
    }

    // The fill's buffer is every pass's u6, in UNORDERED_ACCESS while they run; it rests in COMMON.
    barriers[0] = Transition(fill_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1, barriers);
    if (solved)
    {
        const D3D12_RESOURCE_BARRIER ordered = Ordered(fill_.Get());
        if (gameCamera)
        {
            list->SetPipelineState(gamePipeline_.Get());
            list->Dispatch(1, 1, 1);
            list->ResourceBarrier(1, &ordered);
        }
        else if (picture || assisted)
        {
            // Where each place of the picture was a frame ago; the rounds below fit the camera to them.
            list->SetPipelineState(flowPipeline_.Get());
            list->Dispatch(kFlowColumns / 8, (kFlowRows + 7) / 8, 1);
            list->ResourceBarrier(1, &ordered);
        }
        for (uint32_t round = 0; round < kFitRounds && !gameCamera; ++round)
        {
            list->SetComputeRoot32BitConstant(2, round, 0);
            list->SetPipelineState(fitPipeline_.Get());
            list->Dispatch(kFitGroupsX, kFitRows / 8, 1);
            list->ResourceBarrier(1, &ordered);
            list->SetPipelineState(solvePipeline_.Get());
            list->Dispatch(1, 1, 1);
            list->ResourceBarrier(1, &ordered);
        }
        if (judged)
        {
            list->SetPipelineState(judgePipeline_.Get());
            list->Dispatch((kJudgeColumns + 7) / 8, (kJudgeRows + 7) / 8, 1);
            list->ResourceBarrier(1, &ordered);
        }
        list->SetPipelineState(decidePipeline_.Get());
        list->Dispatch(1, 1, 1);
        list->ResourceBarrier(1, &ordered);
        if (layered)
        {
            const auto pass = [&](ID3D12PipelineState* pipeline, uint32_t round, uint32_t groupsX, uint32_t groupsY) {
                list->SetComputeRoot32BitConstant(2, round, 0);
                list->SetPipelineState(pipeline);
                list->Dispatch(groupsX, groupsY, 1);
                list->ResourceBarrier(1, &ordered);
            };
            const auto vote = [&](uint32_t round) { pass(votePipeline_.Get(), round, kFlowColumns / 8, (kFlowRows + 7) / 8); };
            const auto election = [&](uint32_t first) {
                for (uint32_t round = first; round < first + kLayers; ++round)
                {
                    vote(round);
                    pass(takePipeline_.Get(), round, 1, 1);
                }
            };
            // Every place that moved votes; then, where the camera told enough of them, those it did not.
            vote(LAYER_START);
            election(0);
            vote(LAYER_TELL);
            vote(LAYER_AGAIN);
            election(LAYER_SECOND);
            const uint32_t tilesX = (lumaWidth + layerTile - 1) / layerTile, tilesY = (lumaHeight + layerTile - 1) / layerTile;
            pass(costPipeline_.Get(), 0, (tilesX + 7) / 8, (tilesY + 7) / 8);
            pass(pickPipeline_.Get(), 0, (tilesX + 7) / 8, (tilesY + 7) / 8);
            pass(pickPipeline_.Get(), 1, (tilesX + 7) / 8, (tilesY + 7) / 8);
        }
        if (marks)
        {
            barriers[0] = Transition(stayNow, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, barriers);
            list->SetPipelineState(stayPipeline_.Get());
            list->Dispatch((lumaWidth + 7) / 8, (lumaHeight + 7) / 8, 1);
            barriers[0] = Transition(stayNow, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
            list->ResourceBarrier(1, barriers);
        }
    }

    const UINT outputs = screen ? 4u : 2u;
    barriers[0] = Transition(depthOut, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barriers[1] = Transition(motionOut, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (screen)
    {
        barriers[2] = Transition(depthScreen, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        barriers[3] = Transition(motionScreen, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    list->ResourceBarrier(outputs, barriers);
    list->SetPipelineState(composePipeline_.Get());
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    barriers[0] = Transition(depthOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
    barriers[1] = Transition(motionOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
    if (screen)
    {
        barriers[2] = Transition(depthScreen, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
        barriers[3] = Transition(motionScreen, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
    }
    list->ResourceBarrier(outputs, barriers);

    if (fillReadback >= 0)
    {
        barriers[0] = Transition(fill_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, barriers);
        list->CopyBufferRegion(fillReadbacks_[static_cast<size_t>(fillReadback)].buffer.Get(), 0, fill_.Get(), 0, kFillReportBytes);
        barriers[0] = Transition(fill_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    else
        barriers[0] = Transition(fill_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    list->ResourceBarrier(1, barriers);

    if (summed)
    {
        const uint32_t blocksX = (columns + live_policy::kAuditBlock - 1) / live_policy::kAuditBlock;
        const uint32_t blocksY = (rows + live_policy::kAuditBlock - 1) / live_policy::kAuditBlock;
        list->SetPipelineState(auditPipeline_.Get());
        list->Dispatch((blocksX + 7) / 8, (blocksY + 7) / 8, 1);
        if (testDepth || otherCount) {
            barriers[0] = Ordered(sums_.Get());
            list->ResourceBarrier(1,barriers);
            table.ptr += static_cast<UINT64>(kBlocks * kBlockDescriptors) * descriptorSize_;
            list->SetComputeRootDescriptorTable(1,table);
            list->SetComputeRootConstantBufferView(0,constants_->GetGPUVirtualAddress() + UINT64(otherBlock) * kConstantsBytes);
            list->Dispatch((blocksX + 7) / 8,(blocksY + 7) / 8,1);
        }
        barriers[0] = Transition(sums_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, barriers);
        list->CopyBufferRegion(readbacks_[static_cast<size_t>(readback)].buffer.Get(), 0, sums_.Get(), 0, (testDepth || otherCount) ? 2 * kSumBytes : kSumBytes);
        barriers[0] = Transition(sums_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, barriers);
    }

    // ---- the frame is recorded
    if (summed)
    {
        Readback& slot = readbacks_[static_cast<size_t>(readback)];
        slot.state = Readback::State::eRecorded;
        slot.hypotheses = compare ? hypotheses : 0;
        slot.measured = measure;
        slot.points = measure ? columns * rows : 0;
        slot.depthKey = measure ? scene->depthKey : 0;
        slot.velocityKey = compare ? scene->velocityKey : 0;
        slot.width = compare ? scene->velocityWidth : 0;
        slot.height = compare ? scene->velocityHeight : 0;
        slot.format = compare ? scene->velocityFormat : DXGI_FORMAT_UNKNOWN;
        slot.otherDepthKey = testDepth ? scene->otherDepth.key : 0;
        slot.otherVelocityKey = otherCount ? scene->otherVelocity.key : 0;
        slot.otherHypotheses = otherCount;
        slot.otherFormat = otherCount ? scene->otherVelocity.format : DXGI_FORMAT_UNKNOWN;
        slot.otherWidth = otherCount ? scene->otherVelocity.width : 0;
        slot.otherHeight = otherCount ? scene->otherVelocity.height : 0;
        recorded_ = readback;
    }
    if (fillReadback >= 0)
    {
        Readback& slot = fillReadbacks_[static_cast<size_t>(fillReadback)];
        slot.state = Readback::State::eRecorded;
        slot.frame = frame_;
        slot.texels = uint64_t(width) * height;
        slot.judged = judged;
        slot.layered = layered;
        fillRecorded_ = fillReadback;
    }
    history_ = luma; // without a luma of this frame the next one has nothing to be compared with
    fillHistory_ = luma;
    coarseHistory_ = coarse;
    fillRanLast_ = solved;
    if (luma)
        lumaNext_ ^= 1u;
    if (marks)
    {
        stayNext_ ^= 1u;
        stayFrame_ = frame_;
        stayKnown_ = true;
    }
    submitted_ = false;
    const uint64_t fitFrames = in.cameraFitFrames ? in.cameraFitFrames : kCameraFitFrames;
    const bool cameraRunning = !in.depthMissed && (in.cameraFitFrames ? (solved || fillRanBefore) : fillRanOn);
    const bool fitFresh = fitKnown_ && frame_ >= fitFrame_ && frame_ - fitFrame_ <= fitFrames;
    out.cameraKnown = cameraRunning && fitFresh;
    out.cameraSolved = solved;
    out.cameraWhy = out.cameraKnown ? "" : !cameraRunning ? "not_running" : !fitKnown_ ? "no_fit" : "too_old";
    if (gameCamera)
    {
        // The game's own, for this very frame. alpha.38 fold: optiinput.6's reason stays empty with it.
        out.cameraKnown = true;
        out.cameraWhy = "";
        std::memcpy(out.camera, scene->gameCamera, sizeof(out.camera));
        out.cameraAge = 0;
    }
    else if (out.cameraKnown)
    {
        std::memcpy(out.camera, fit_, sizeof(fit_));
        out.cameraAge = static_cast<uint32_t>(frame_ - fitFrame_);
    }
    ++frame_;

    out.depth = depthOut;
    out.motion = motionOut;
    out.screenDepth = depthScreen;
    out.screenMotion = motionScreen;
    out.width = width;
    out.height = height;
    out.sceneDepth = sceneDepth;
    out.sceneMotion = sceneMotion;
    out.pictureMotion = picture;
    out.pictureFit = picture && out.cameraKnown;
    out.reversedKnown = directionKnown;
    out.reversed = published;

    if (skipped)
    {
        uint32_t held = 0;
        if (notes_.Pass(held))
            Log(L"audit_skipped reason=%hs image=%llux%u format=%u earlier_unlogged=%u", skipped,
                static_cast<unsigned long long>(image.Width), image.Height, static_cast<unsigned>(image.Format), held);
    }
    return true;
}

bool Composer::Record(ID3D12GraphicsCommandList* list, const Inputs& in, live::FeedFrame& out) noexcept
{
    out = live::FeedFrame{};
    try
    {
        std::lock_guard lock(mutex_);
        bool recorded = false;
        try
        {
            recorded = RecordLocked(list, in, out);
        }
        catch (...)
        {
            Refuse("record_exception"); // only allocations throw, and they come before the first command
        }
        if (recorded)
            return true;
        history_ = false; // a frame the audit did not see: the stored luma is no longer the previous frame's
        fillHistory_ = false;
        coarseHistory_ = false;
        fillRanLast_ = false;
    }
    catch (...) {}
    out = live::FeedFrame{};
    return false;
}

void Composer::Submitted(ID3D12CommandQueue* queue) noexcept
{
    if (!queue)
        return;
    try
    {
        std::lock_guard lock(mutex_);
        if (!created_.load(std::memory_order_relaxed))
            return;
        // A failed signal still leaves a submitted list. A later successful marker on the
        // ordered queue must cover this block before the CPU may rewrite it.
        if (!submitted_ && frame_) blockFence_[(frame_ - 1) % kBlocks] = signalled_ + 1;
        submitted_ = true;
        const auto abandon = [&](const char* reason) {
            if (recorded_ >= 0)
                readbacks_[static_cast<size_t>(recorded_)].state = Readback::State::eFree;
            recorded_ = -1;
            if (fillRecorded_ >= 0)
                fillReadbacks_[static_cast<size_t>(fillRecorded_)].state = Readback::State::eFree;
            fillRecorded_ = -1;
            history_ = false;
            fillHistory_ = false;
            coarseHistory_ = false;
            fillRanLast_ = false;
            stayKnown_ = false;
            Refuse(reason);
        };
        if (queue_.Get() != queue)
        {
            ComPtr<ID3D12Device> device;
            if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || device.Get() != device_.Get())
                return abandon("queue_of_another_device");
            queue_ = queue;
        }
        const uint64_t value = signalled_ + 1;
        if (FAILED(queue->Signal(fence_.Get(), value)))
            return abandon("signal");
        signalled_ = value;
        if (recorded_ >= 0)
        {
            Readback& slot = readbacks_[static_cast<size_t>(recorded_)];
            slot.fence = value;
            slot.state = Readback::State::eWaiting;
            recorded_ = -1;
        }
        if (fillRecorded_ >= 0)
        {
            Readback& slot = fillReadbacks_[static_cast<size_t>(fillRecorded_)];
            slot.fence = value;
            slot.state = Readback::State::eWaiting;
            fillRecorded_ = -1;
        }
    }
    catch (...) {}
}

uint32_t Composer::Collect(live_policy::AuditPair* pairs, uint32_t capacity) noexcept
{
    if (!pairs || !capacity)
        return 0;
    try
    {
        std::lock_guard lock(mutex_);
        if (!created_.load(std::memory_order_relaxed))
            return 0;
        const uint64_t done = fence_->GetCompletedValue();
        if (done == UINT64_MAX)
        {
            // The device is gone: what the buffers hold was never written.
            DropSumsLocked();
            return 0;
        }
        uint32_t written = 0;
        while (written < capacity)
        {
            Readback* oldest = nullptr;
            for (Readback& readback : readbacks_)
                if (readback.state == Readback::State::eWaiting && (!oldest || readback.fence < oldest->fence))
                    oldest = &readback;
            if (!oldest || oldest->fence > done)
                break; // never waited for: it is there by the next call
            oldest->state = Readback::State::eFree;
            uint32_t words[2 * kSumWords]{};
            const bool more = oldest->otherDepthKey || oldest->otherVelocityKey;
            const size_t bytes = more ? 2 * kSumBytes : kSumBytes;
            void* mapped = nullptr;
            const D3D12_RANGE read{0, bytes};
            if (FAILED(oldest->buffer->Map(0, &read, &mapped)) || !mapped)
                continue;
            std::memcpy(words, mapped, bytes);
            const D3D12_RANGE none{0, 0};
            oldest->buffer->Unmap(0, &none);
            if (words[0] > kMaxAuditSamples)
                continue; // not sums this module wrote
            live_policy::AuditPair pair{};
            pair.compared = oldest->hypotheses != 0;
            pair.samples = words[0];
            pair.noData = words[1];
            pair.still = words[2];
            if (oldest->measured)
            {
                pair.orient.edges[0] = words[4];
                pair.orient.steps[0] = words[5];
                pair.orient.edges[1] = words[6];
                pair.orient.steps[1] = words[7];
                pair.depthPoints = oldest->points;
                pair.depthVaried = words[3];
            }
            for (uint32_t index = 0; index < oldest->hypotheses && index < live_policy::kMaxHypotheses; ++index)
                pair.warped[index] = words[kHypothesisWord + index];
            pair.depthKey = oldest->depthKey;
            pair.velocityKey = oldest->velocityKey;
            pair.velocityWidth = oldest->width;
            pair.velocityHeight = oldest->height;
            pair.velocityFormat = oldest->format;
            pairs[written++] = pair;
            if (more && written < capacity && words[kSumWords] <= kMaxAuditSamples) {
                const auto* data = words + kSumWords;
                live_policy::AuditPair other{};
                other.alternative = true;
                other.depthKey = oldest->otherDepthKey;
                other.velocityKey = oldest->otherVelocityKey;
                other.velocityWidth = oldest->otherWidth;
                other.velocityHeight = oldest->otherHeight;
                other.velocityFormat = oldest->otherFormat;
                other.compared = oldest->otherHypotheses != 0;
                other.samples = data[0];
                other.noData = data[1];
                other.still = data[2];
                if (other.depthKey) {
                    other.orient.edges[0] = data[4];
                    other.orient.steps[0] = data[5];
                    other.orient.edges[1] = data[6];
                    other.orient.steps[1] = data[7];
                }
                for (uint32_t j = 0; j < oldest->otherHypotheses && j < live_policy::kMaxHypotheses; ++j)
                    other.warped[j] = data[kHypothesisWord + j];
                pairs[written++] = other;
            }
        }
        return written;
    }
    catch (...)
    {
        return 0;
    }
}

uint32_t Composer::CollectFill(FillReport& into) noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        if (!created_.load(std::memory_order_relaxed))
            return 0;
        const uint64_t done = fence_->GetCompletedValue();
        if (done == UINT64_MAX)
        {
            // The device is gone: what the buffers hold was never written.
            for (Readback& readback : fillReadbacks_)
                readback.state = Readback::State::eFree;
            fillRecorded_ = -1;
            return 0;
        }
        uint32_t frames = 0;
        for (Readback& readback : fillReadbacks_)
        {
            // In any order: the report is a sum.
            if (readback.state != Readback::State::eWaiting || readback.fence > done)
                continue;
            readback.state = Readback::State::eFree;
            uint32_t words[kFillReportWords]{};
            void* mapped = nullptr;
            const D3D12_RANGE read{0, static_cast<SIZE_T>(kFillReportBytes)};
            if (FAILED(readback.buffer->Map(0, &read, &mapped)) || !mapped)
                continue;
            std::memcpy(words, mapped, kFillReportBytes);
            const D3D12_RANGE none{0, 0};
            readback.buffer->Unmap(0, &none);
            const auto real = [&](uint32_t index) {
                float value = 0.0f;
                std::memcpy(&value, &words[index], sizeof(value));
                return value;
            };
            const uint32_t last = (kFitRounds - 1) * kModelWords, counts = kFillCountsWord;
            const float points = real(12), kept = real(last + 12);
            // Not counts this module wrote.
            if (!(points >= 0.0f && points <= float(kFitColumns * kFitRows)) || !(kept >= 0.0f && kept <= points)
                || uint64_t(words[counts + 2]) > readback.texels
                || uint64_t(words[counts + 1]) + words[counts + 9] > words[counts + 2]
                || uint64_t(words[counts + 10]) > readback.texels || words[counts + 11] > words[counts + 10]
                || words[counts + 15] > words[counts + 10] || words[kStayedWord] > words[counts + 9]
                || words[counts + 3] > kJudgeColumns * kJudgeRows)
                continue;
            ++frames;
            ++into.frames;
            into.texels += readback.texels;
            into.points += uint64_t(points);
            into.empty += words[counts + 2];
            into.filled += words[counts + 1];
            into.carried += words[counts + 9];
            into.stayed += words[kStayedWord];
            into.off += words[counts + 10];
            into.replaced += words[counts + 11];
            into.backed += words[counts + 15];
            if (words[counts + 13])
                ++into.picture;
            if (readback.layered && words[kLayersFoundWord] <= kLayers && words[kLayerTexelsWord] <= words[counts + 1])
            {
                ++into.layered;
                into.layers += words[kLayersFoundWord];
                into.layerTexels += words[kLayerTexelsWord];
            }
            // gamecam.1: a frame whose fill wrote less than the camera's whole motion (FILL_FADE).
            if (real(counts + 14) < 1.0f && words[counts + 6])
                ++into.faded;
            // A frame that took the last fit that held is counted as held, not fitted; one with the game's own camera
            // as neither.
            const bool held = words[counts + 8] != 0;
            if (held)
                ++into.held;
            else if (words[counts + 12])
                ++into.game;
            else if (words[last + 11])
            {
                ++into.fitted;
                into.kept += uint64_t(kept);
                into.miss += real(last + 13);
                into.motion += real(last + 14);
                into.nearest = real(counts + 0);
            }
            // The newest fit that held, for the generator (FeedFrame::camera); a held frame's is the last one that held.
            if (words[last + 11] && (!fitKnown_ || readback.frame > fitFrame_))
            {
                float coefficients[11]{};
                bool finite = true;
                for (uint32_t k = 0; k < 11; ++k)
                {
                    coefficients[k] = real(last + k);
                    finite = finite && std::isfinite(coefficients[k]);
                }
                if (finite)
                {
                    std::memcpy(fit_, coefficients, sizeof(fit_));
                    fitFrame_ = readback.frame;
                    fitKnown_ = true;
                }
            }
            if (words[last + 11] && readback.judged)
            {
                ++into.judged;
                into.still += words[counts + 4];
                into.moved += words[counts + 5];
                into.judgePoints += words[counts + 3];
            }
            if (words[counts + 6])
                ++into.used;
        }
        return frames;
    }
    catch (...)
    {
        return 0;
    }
}

void Composer::DropCameraLocked() noexcept
{
    fillHistory_ = coarseHistory_ = false;
    DropFitsLocked();
}

void Composer::DropFitsLocked() noexcept
{
    fillRanLast_ = false;
    fitKnown_ = false;
    fitFrame_ = 0;
    stayKnown_ = false;
    // A pending fit cannot become the first camera of a different scene or queue.
    for (Readback& readback : fillReadbacks_) readback.state = Readback::State::eFree;
    fillRecorded_ = -1;
}

void Composer::ForgetCamera() noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        DropFitsLocked();
    }
    catch (...) {}
}

void Composer::ResetHistory(bool resetCamera) noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        history_ = false;
        // Sums still on their way belong to what the caller just let go of (another velocity target has other
        // hypotheses behind the same indices).
        DropSumsLocked();
        if (resetCamera) DropCameraLocked();
    }
    catch (...) {}
}
}

bool Create(ID3D12Device* device, const char*& why) noexcept
{
    Composer* const composer = TheComposer();
    if (!composer)
    {
        why = "out_of_memory";
        return false;
    }
    return composer->Create(device, why);
}

void Destroy() noexcept
{
    if (Composer* const composer = TheComposer())
        composer->Destroy();
}

bool Created() noexcept
{
    const Composer* const composer = TheComposer();
    return composer && composer->Created();
}

// On return the list's descriptor heaps, compute root signature and pipeline state are the composer's: a caller
// that goes on recording sets its own again. Resource states are as they were (the image) or as FeedFrame says
// (the outputs rest in NON_PIXEL_SHADER_RESOURCE). Every list Record wrote to is reported with Submitted once it
// was executed; a frame without that report is taken as never run.
bool Record(ID3D12GraphicsCommandList* list, const Inputs& in, live::FeedFrame& out) noexcept
{
    Composer* const composer = TheComposer();
    if (!composer)
    {
        out = live::FeedFrame{};
        return false;
    }
    return composer->Record(list, in, out);
}

void Submitted(ID3D12CommandQueue* queue) noexcept
{
    if (Composer* const composer = TheComposer())
        composer->Submitted(queue);
}

uint32_t Collect(live_policy::AuditPair* pairs, uint32_t capacity) noexcept
{
    Composer* const composer = TheComposer();
    return composer ? composer->Collect(pairs, capacity) : 0;
}

uint32_t CollectFill(FillReport& into) noexcept
{
    Composer* const composer = TheComposer();
    return composer ? composer->CollectFill(into) : 0;
}

void ResetHistory(bool resetCamera) noexcept
{
    if (Composer* const composer = TheComposer())
        composer->ResetHistory(resetCamera);
}

void ForgetCamera() noexcept
{
    if (Composer* const composer = TheComposer())
        composer->ForgetCamera();
}
}
