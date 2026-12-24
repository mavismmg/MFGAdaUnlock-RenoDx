// SceneFeed live: run the embedded composer and layer shaders on WARP without a runtime HLSL compiler.
// The "game" is a picture of grey blocks that moves a known number of pixels every frame, a velocity texture that
// says so in one encoding, and a depth texture with a value of its own in every texel. From the sums the composer
// brings back, live_policy::Audit has to find that encoding and no other; with it the composer has to write the
// motion a generator is owed (pixels, from this frame to the last one) beside the depth exactly as the game wrote it.
// A second velocity texture holds live_policy::Bias::eUnreal's encoding with a quarter of it never written, for the
// marker rule; a third, half the size, tells every place apart, for the mapping between sizes.
// Scene targets stored upside down (an engine that turns the picture over at the end): the composer writes them the
// right way up, the audit finds the mirrored reading when the picture can tell it from the upright ones, and the
// depth's edges are set against the image's both ways up.
// The camera-motion fill: a game that left its distant ground and a cockpit without vectors gets the camera's motion
// on the ground and none on the cockpit, from its first frame on; a frame whose vectors are too few (one corner) takes
// the last fit for 4 frames and then no longer; nothing when switched off, or for a small motion beside a picture
// that stands still.
// Where a vector the game wrote disagrees with the camera's motion (CameraMotion): a patch of ground with half the
// picture's move keeps it, takes the camera's motion, or takes it because the picture bears the camera out; a figure
// that stands still on the screen keeps its own vector unless the camera's motion is given everywhere.
// The game's own camera (ue4view.1, Inputs::gameCamera): it fills the distant ground and the cockpit alike in place of
// a fit, from its first frame on, and the generator gets it for that very frame, with or without the fill.
// What stays put on the screen in a game that writes no vectors (staymask.1): a flat panel over a moving world, the
// camera turning one way and then the other, keeps zero vectors along the edges no single frame could tell.
// With the D3D12 debug layer installed, anything it calls an error fails the test
// (MFG_HARNESS_SCENEFEED_NO_DEBUG_LAYER=1 runs without it).
// Exit code 77: no WARP device on this machine (not a failure of the composer).
#include "scene_feed/live_compose.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/layer_probe.h"
#include "single_module.h"
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <limits>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace compose = scene_feed::compose;
namespace live = scene_feed::live;
namespace live_policy = scene_feed::live_policy;

namespace
{
int g_refusalLines = 0, g_strayLines = 0;
bool g_embedded = false, g_unexpectedModule = false;
}

// The two functions of the module the composer calls: its log, and its loader for System32 libraries.
namespace single_module
{
void Log(const wchar_t* text) noexcept
{
    static const wchar_t kPrefix[] = L"SCENEFEED_LIVE compose ";
    if (std::wcsncmp(text, kPrefix, _countof(kPrefix) - 1)) ++g_strayLines;
    if (std::wcsstr(text, L"record_failed")) ++g_refusalLines;
    if (std::wcsstr(text, L"shaders=embedded_dxbc")) g_embedded = true;
    std::printf("%ls\n", text);
}
HMODULE LoadSystemModule(const wchar_t* basename) noexcept
{
    // The composer and layer probe only need D3D12 to serialize root signatures.
    if (!basename || std::wcscmp(basename, L"d3d12.dll"))
    {
        g_unexpectedModule = true;
        return nullptr;
    }
    return LoadLibraryExW(basename, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}
}

namespace
{
constexpr UINT kWidth = 512, kHeight = 384;                          // the presented image and the scene's targets
constexpr UINT kHalfWidth = kWidth / 2, kHalfHeight = kHeight / 2;   // the audit's luma, and a half-size velocity target
// How far the picture moves each frame, in image pixels (+Y down: it moves right and up). Even numbers: the audit's
// luma has half the image's size, and a move of whole luma texels makes the right decoding cost exactly nothing
// wherever it can be judged.
constexpr int kMoveX = 6, kMoveY = -4;
// What a generator is owed: from a pixel to where its surface was a frame ago.
constexpr float kVectorX = -float(kMoveX), kVectorY = -float(kMoveY);
// Ten pixels are five luma texels, which share no factor with the audit's spacing: every frame has sample points on
// both sides of the blocks' edges. (Blocks of sixteen pixels put all of them inside a block on some frames, and a
// pair of frames that looks still is not counted.)
constexpr int kBlock = 10;
constexpr int kLearnFrames = 40;
// The ledge: a picture and a depth that both change at this row and nowhere else. Its luma row (46) is a row of the
// audit's grid (4 * 11 + 2), so the two luma texels the edge rule compares lie on either side of it. Read with its
// rows mirrored, the depth's edge falls between the neighbours of grid row 146 (4 * 36 + 2), where the picture is flat.
constexpr UINT kLedgeRow = 92;
constexpr uint8_t kLedgeAbove = 200, kLedgeBelow = 40;
static_assert(live_policy::kAuditStride == 4 && kLedgeRow / 2 == 4 * 11 + 2 && kLedgeRow % 2 == 0);
constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
// The grid the composer lays over an image of this size: half its size in luma, one point every kAuditStride texels.
constexpr uint32_t kSamples = (kHalfWidth / live_policy::kAuditStride) * (kHalfHeight / live_policy::kAuditStride);
static_assert(kSamples >= live_policy::kMinAuditSamples && kSamples % 16 == 0);
static_assert(kMoveX % 2 == 0 && kMoveY % 2 == 0 && kBlock % 2 == 0);

int Fail(const char* what)
{
    std::printf("FAILED: %s\n", what);
    return 1;
}

int Skip(const char* why)
{
    std::printf("SKIPPED: %s\n", why);
    return 77;
}

uint16_t ToHalf(float value) noexcept
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exponent = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mantissa = bits & 0x7FFFFFu;
    if (exponent <= 0)
    {
        if (exponent < -10) return uint16_t(sign);   // too small for a half: zero
        mantissa |= 0x800000u;
        const uint32_t shift = uint32_t(14 - exponent);
        uint32_t half = mantissa >> shift;
        if ((mantissa >> (shift - 1)) & 1u) ++half;
        return uint16_t(sign | half);
    }
    if (exponent >= 31) return uint16_t(sign | 0x7C00u);
    uint32_t half = (uint32_t(exponent) << 10) | (mantissa >> 13);
    if (mantissa & 0x1000u) ++half;   // a carry out of the mantissa belongs in the exponent
    return uint16_t(sign | half);
}

float FromHalf(uint16_t half) noexcept
{
    const int exponent = (half >> 10) & 0x1F, mantissa = half & 0x3FF;
    float value = 0.0f;
    if (exponent == 0) value = std::ldexp(float(mantissa), -24);
    else if (exponent == 31) value = mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else value = std::ldexp(float(mantissa + 1024), exponent - 25);
    return (half & 0x8000) ? -value : value;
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

bool MakeBuffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)));
}

struct Gpu
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE done = nullptr;
    uint64_t value = 0;

    bool CreateObjects()
    {
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return done && SUCCEEDED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
            && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
            && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
            && SUCCEEDED(list->Close()) && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }

    // The feed resets its list the same way: no pipeline state.
    bool Begin()
    {
        return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr));
    }

    // Runs the list to its end. `composed`: Record wrote to it, and the composer is told it was submitted.
    bool Finish(bool composed)
    {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (composed) compose::Submitted(queue.Get());
        if (FAILED(queue->Signal(fence.Get(), ++value))) return false;
        if (fence->GetCompletedValue() < value)
        {
            if (FAILED(fence->SetEventOnCompletion(value, done)) || WaitForSingleObject(done, 60000) != WAIT_OBJECT_0) return false;
        }
        return true;
    }
};

// A texture of the game's with the upload buffer that fills it.
struct Source
{
    ComPtr<ID3D12Resource> texture, upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint8_t* mapped = nullptr;
    UINT width = 0, height = 0;
    D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COMMON;

    uint8_t* Row(UINT y) const noexcept
    {
        return mapped + static_cast<size_t>(footprint.Offset) + static_cast<size_t>(y) * footprint.Footprint.RowPitch;
    }
};

bool MakeSource(Gpu& gpu, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES rest, Source& out)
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
    desc.Flags = flags;
    if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, rest, nullptr, IID_PPV_ARGS(&out.texture))))
        return false;
    UINT64 total = 0;
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &out.footprint, nullptr, nullptr, &total);
    void* mapped = nullptr;
    if (!total || !MakeBuffer(gpu.device.Get(), total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, out.upload)
        || FAILED(out.upload->Map(0, nullptr, &mapped)) || !mapped)
        return false;
    out.mapped = static_cast<uint8_t*>(mapped);
    out.width = width;
    out.height = height;
    out.rest = rest;
    return true;
}

// Copies what the upload buffer holds into the texture, and leaves the texture in the state it rests in.
void Upload(ID3D12GraphicsCommandList* list, const Source& source)
{
    const D3D12_RESOURCE_BARRIER toCopy = Transition(source.texture.Get(), source.rest, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = source.texture.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = 0;
    from.pResource = source.upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = source.footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    const D3D12_RESOURCE_BARRIER toRest = Transition(source.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, source.rest);
    list->ResourceBarrier(1, &toRest);
}

// ---------------------------------------------------------------- what the game's textures hold
// The picture: grey blocks, each with a shade of its own, so no two places look alike.
uint8_t Shade(int x, int y) noexcept
{
    // The offset keeps the block numbers positive however far the picture has moved.
    const uint32_t column = uint32_t(x + (1 << 20)) / uint32_t(kBlock), row = uint32_t(y + (1 << 20)) / uint32_t(kBlock);
    uint32_t hash = (column * 0x9E3779B1u) ^ (row * 0x85EBCA77u);
    hash ^= hash >> 15;
    hash *= 0x2C1B3C6Du;
    hash ^= hash >> 12;
    hash *= 0x297A2D39u;
    hash ^= hash >> 15;
    return uint8_t(24u + hash % 208u);
}

// Where the game's vectors disagree with the camera's motion (CameraMotion), both on the distant ground of the fill's
// scene: a patch the game gave half the picture's move (a still surface with a wrong vector), and a figure that stands
// still on the screen (one the camera carries along) with a vector of next to nothing.
constexpr UINT kPatchLeft = 288, kPatchRight = 352, kPatchTop = 128, kPatchBottom = 176;
constexpr UINT kFigureLeft = 96, kFigureRight = 144, kFigureTop = 200, kFigureBottom = 248;
constexpr uint64_t kPatchTexels = uint64_t(kPatchRight - kPatchLeft) * (kPatchBottom - kPatchTop);
constexpr uint64_t kFigureTexels = uint64_t(kFigureRight - kFigureLeft) * (kFigureBottom - kFigureTop);

bool InPatch(UINT x, UINT y) noexcept
{
    return x >= kPatchLeft && x < kPatchRight && y >= kPatchTop && y < kPatchBottom;
}

bool InFigure(UINT x, UINT y) noexcept
{
    return x >= kFigureLeft && x < kFigureRight && y >= kFigureTop && y < kFigureBottom;
}

// The bands of a 2D game (flat2d.1): a sky that stands still, hills that scroll and a ground that scrolls three times as
// fast, each a third of the picture's height, in image pixels a frame to the right.
constexpr UINT kBandRows = kHeight / 3;
constexpr int kBandMoves[3] = {0, 4, 12};
int BandMove(UINT y) noexcept { return kBandMoves[(std::min)(y / kBandRows, 2u)]; }

// A flat panel that stands still on the screen (an interface): one shade, so only its edges tell that it stays.
constexpr UINT kPanelLeft = 160, kPanelRight = 320, kPanelTop = 120, kPanelBottom = 220;
constexpr uint8_t kPanelShade = 6;   // darker than any block of the picture (Shade)

bool InPanel(UINT x, UINT y) noexcept
{
    return x >= kPanelLeft && x < kPanelRight && y >= kPanelTop && y < kPanelBottom;
}

// What the game shows: the moving picture; the same with its lower half standing still; the ledge; the picture
// standing still; the moving picture with the figure standing still in it; the bands; a fast
// turn past a plain wall; the moving picture under the panel; or a fine texture that stands still, drawn with jitter.
enum class Picture { eMoving, eLowerStill, eLedge, eStill, eFigureStill, eBands, ePlainWall, ePanel, eJittered };
// The plain wall (Mirror's Edge Catalyst, 22 Dec): the picture moves kTurnX pixels a frame, and the wall in its middle
// rows shows nothing but a soft shading that stays put on the screen: a step of 255 every eight pixels.
constexpr int kTurnX = 120;
constexpr UINT kWallTop = 96, kWallBottom = 288;
uint8_t WallShade(UINT x) noexcept
{
    return uint8_t(60u + x / 8u);
}

// Where frame `frame` of Picture::eJittered is drawn, in pixels: as the mod moves a game's view while DLSS runs.
void JitterAt(int frame, float& x, float& y) noexcept
{
    constexpr float kX[] = {0.0f, -0.25f, 0.25f, -0.375f, 0.125f, -0.125f, 0.375f, -0.4375f};
    constexpr float kY[] = {-0.1667f, 0.1667f, -0.3889f, -0.0556f, 0.2778f, -0.2778f, 0.0556f, 0.3889f};
    x = kX[frame & 7];
    y = kY[frame & 7];
}

// Its texture: a shade of its own for every texel, one texel to 2.3 pixels, read between them as a game's sampler does.
uint8_t FineShade(float x, float y) noexcept
{
    const float u = x / 2.3f + 16.0f, v = y / 2.3f + 16.0f;
    const int column = int(u), row = int(v);
    const float right = u - float(column), down = v - float(row);
    const auto at = [&](int c, int r) { return float(Shade(c * kBlock, r * kBlock)); };
    return uint8_t(0.5f + (at(column, row) * (1.0f - right) + at(column + 1, row) * right) * (1.0f - down)
        + (at(column, row + 1) * (1.0f - right) + at(column + 1, row + 1) * right) * down);
}

void Paint(const Source& image, int frame, Picture picture, int moveX = kMoveX, int moveY = kMoveY) noexcept
{
    float jitterX = 0.0f, jitterY = 0.0f;
    JitterAt(frame, jitterX, jitterY);
    for (UINT y = 0; y < image.height; ++y)
    {
        uint8_t* const row = image.Row(y);
        const bool still = picture == Picture::eStill || (picture == Picture::eLowerStill && y >= image.height / 2);
        const bool turning = picture == Picture::ePlainWall, wall = turning && y >= kWallTop && y < kWallBottom;
        for (UINT x = 0; x < image.width; ++x)
        {
            const int moved = still || (picture == Picture::eFigureStill && InFigure(x, y)) ? 0 : frame;
            const uint8_t shade = picture == Picture::eLedge ? (y < kLedgeRow ? kLedgeAbove : kLedgeBelow)
                : picture == Picture::eJittered ? FineShade(float(x) - jitterX, float(y) - jitterY)
                : picture == Picture::eBands ? Shade(int(x) - BandMove(y) * frame, int(y))
                : wall ? WallShade(x) : turning ? Shade(int(x) - kTurnX * frame, int(y))
                : picture == Picture::ePanel && InPanel(x, y) ? kPanelShade
                : Shade(int(x) - moveX * moved, int(y) - moveY * moved);
            row[x * 4 + 0] = shade;
            row[x * 4 + 1] = shade;
            row[x * 4 + 2] = shade;
            row[x * 4 + 3] = 255;
        }
    }
}

float SceneDepth(UINT x, UINT y) noexcept
{
    return 0.25f + 0.5f * float((x * 7u + y * 13u) % 1024u) / 1024.0f;
}

uint16_t Depth16(UINT x, UINT y) noexcept
{
    return uint16_t(x * 97u + y * 31u);
}
static_assert((kWidth - 1) * 97u + (kHeight - 1) * 31u < 65536u);

// The float target, the size of the image: every texel says how far the picture moved, as a share of the screen,
// right and up being positive. Only "plain/uv/x-/y+" turns that into the pixels a generator is owed.
void FloatAt(uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = ToHalf(float(kMoveX) / float(kWidth));
    storedY = ToHalf(float(-kMoveY) / float(kHeight));
}

// The float target of a game that draws its scene upside down, for a picture whose upper half moves: the texture's
// lower rows hold the vector, its upper rows nothing. Only "plain/uv/x-/y+/flip" gives every place its own.
void TurnedAt(UINT, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = storedY = 0;
    if (y >= kHeight / 2) FloatAt(storedX, storedY);
}

// The ledge's depth, reversed (far is 0): near above the row, far below it.
float LedgeDepth(UINT, UINT y) noexcept
{
    return y < kLedgeRow ? 0.5f : 0.125f;
}

// The half-size float target: steps of two image pixels in groups of four texels, so a texel's place can be told
// from its value. One group in four stores an x of exactly zero, one in sixteen nothing at all.
void StepsAt(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = ToHalf(float(((x / 4) % 4) * 2) / float(kWidth));
    storedY = ToHalf(float(((y / 4) % 4) * 2) / float(kHeight));
}

// live_policy::Bias::eUnreal's encoding of a vector in NDC units.
uint16_t UnrealStored(float ndc) noexcept
{
    return uint16_t(32767 + std::lround(ndc * (0.499f * 0.5f) * 65535.0f));
}

// live_policy::Bias::eUnreal5's encoding of the same: the square root of the vector, packed alike.
uint16_t Unreal5Stored(float ndc) noexcept
{
    return UnrealStored((ndc < 0.0f ? -1.0f : 1.0f) * std::sqrt(2.0f * std::fabs(ndc)));
}

// The 16-bit unsigned target: the picture's move in that encoding, and a left quarter the game never wrote. Its
// upper half is cleared; its lower half has an x of zero beside a y left over from something else.
void UnrealAt(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = UnrealStored(float(kMoveX) / (0.5f * float(kWidth)));
    storedY = UnrealStored(float(-kMoveY) / (0.5f * float(kHeight)));
    if (x < kWidth / 4)
    {
        storedX = 0;
        if (y < kHeight / 2) storedY = 0;
    }
}

// The same target as Unreal Engine 5 stores it.
void Unreal5At(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    UnrealAt(x, y, storedX, storedY);
    if (x < kWidth / 4) return;
    storedX = Unreal5Stored(float(kMoveX) / (0.5f * float(kWidth)));
    storedY = Unreal5Stored(float(-kMoveY) / (0.5f * float(kHeight)));
}

template <typename At>
void FillPairs(const Source& target, At at) noexcept
{
    for (UINT y = 0; y < target.height; ++y)
        for (UINT x = 0; x < target.width; ++x)
        {
            uint16_t texel[2]{};
            at(x, y, texel[0], texel[1]);
            std::memcpy(target.Row(y) + size_t(x) * 4, texel, sizeof(texel));
        }
}

// ---------------------------------------------------------------- the camera-motion fill's scene
// Reversed depth: the far plane (0) above kFillTop, distant ground down to kFillBottom, near ground below it, and a
// block nearer than all of it (a cockpit). The game wrote the picture's move everywhere but on the distant ground and
// the cockpit, which it left at exactly zero.
constexpr UINT kFillTop = 96, kFillBottom = 288;
constexpr UINT kCockpitLeft = 400, kCockpitRight = 480, kCockpitTop = 300, kCockpitBottom = 360;
constexpr uint64_t kFillFilledTexels = uint64_t(kFillBottom - kFillTop) * kWidth;
constexpr uint64_t kFillEmptyTexels = kFillFilledTexels + uint64_t(kCockpitRight - kCockpitLeft) * (kCockpitBottom - kCockpitTop);
static_assert(kCockpitTop >= kFillBottom && kCockpitBottom <= kHeight && kCockpitRight <= kWidth);
// A game that wrote vectors in the top left corner only: too few places, too close together, to tell the camera's
// motion by.
constexpr UINT kCornerSide = 96;

bool InCockpit(UINT x, UINT y) noexcept
{
    return x >= kCockpitLeft && x < kCockpitRight && y >= kCockpitTop && y < kCockpitBottom;
}

bool DistantGround(UINT, UINT y) noexcept
{
    return y >= kFillTop && y < kFillBottom;
}

float FillDepth(UINT x, UINT y) noexcept
{
    if (InCockpit(x, y)) return 0.5f;
    if (y < kFillTop) return 0.0f;
    if (y < kFillBottom) return 0.002f + 0.00001f * float(x % 13u);
    return 0.02f + 0.0001f * float(y % 7u);
}

void FillVelocityAt(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = storedY = 0;
    if (!DistantGround(x, y) && !InCockpit(x, y)) FloatAt(storedX, storedY);
}

void CornerVelocityAt(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = storedY = 0;
    if (x < kCornerSide && y < kCornerSide) FloatAt(storedX, storedY);
}

// The fill's scene with a small motion, one pixel to the left (a camera at rest beside swaying plants fits one).
constexpr float kSmallVectorX = -1.0f;
void SmallFillAt(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = storedY = 0;
    if (!DistantGround(x, y) && !InCockpit(x, y)) storedX = ToHalf(-kSmallVectorX / float(kWidth));
}

// The fill's scene turning fast (Picture::ePlainWall): the game wrote the turn everywhere but on the distant ground, which
// is the wall, and the cockpit.
static_assert(kWallTop == kFillTop && kWallBottom == kFillBottom);
void TurnVelocityAt(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = storedY = 0;
    if (!DistantGround(x, y) && !InCockpit(x, y)) storedX = ToHalf(float(kTurnX) / float(kWidth));
}

// The fill's scene with the picture's move written on the distant ground too, but for the patch (half the move) and
// the figure (next to nothing: an x of 1/65536 of the screen, 0.0078 pixels, so that it is not "nothing written").
// The cockpit is left at zero as before.
constexpr float kFigureVectorX = -float(kWidth) / 65536.0f;
void MisfitVelocityAt(UINT x, UINT y, uint16_t& storedX, uint16_t& storedY) noexcept
{
    storedX = storedY = 0;
    if (InCockpit(x, y)) return;
    if (InFigure(x, y)) storedX = ToHalf(1.0f / 65536.0f);
    else if (InPatch(x, y))
    {
        storedX = ToHalf(0.5f * float(kMoveX) / float(kWidth));
        storedY = ToHalf(0.5f * float(-kMoveY) / float(kHeight));
    }
    else FloatAt(storedX, storedY);
}

// ---------------------------------------------------------------- the game
struct Game
{
    Gpu gpu;
    Source image, depth, depth16, velocity, halfVelocity, unrealVelocity, unreal5Velocity, turnedVelocity, ledgeDepth;
    Source fillDepth, fillVelocity, cornerVelocity, smallVelocity, turnVelocity, turnWhole, misfitVelocity;
    Source emptyDepth;   // flat2d.1: what a target holds that was cleared and never written
    int frame = 0;
    int moveX = kMoveX, moveY = kMoveY;   // how far the picture moves from one frame to the next, in pixels
    Picture picture = Picture::eMoving;

    bool Create()
    {
        // The image rests in the state a back buffer is presented in. Velocity targets are typeless with typed
        // views, as games make them; the depth copies are plain textures of the depth formats' typeless families.
        if (!MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PRESENT, image)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, kRead, depth)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16_TYPELESS, D3D12_RESOURCE_FLAG_NONE, kRead, depth16)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead, velocity)
            || !MakeSource(gpu, kHalfWidth, kHalfHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                halfVelocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                unrealVelocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                unreal5Velocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                turnedVelocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, kRead, ledgeDepth)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, kRead, fillDepth)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, kRead, emptyDepth)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                fillVelocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                cornerVelocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                smallVelocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                turnVelocity)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                turnWhole)
            || !MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead,
                misfitVelocity))
            return false;
        for (UINT y = 0; y < kHeight; ++y)
            for (UINT x = 0; x < kWidth; ++x)
            {
                const float value = SceneDepth(x, y);
                std::memcpy(depth.Row(y) + size_t(x) * 4, &value, sizeof(value));
                const uint16_t value16 = Depth16(x, y);
                std::memcpy(depth16.Row(y) + size_t(x) * 2, &value16, sizeof(value16));
                const float ledge = LedgeDepth(x, y);
                std::memcpy(ledgeDepth.Row(y) + size_t(x) * 4, &ledge, sizeof(ledge));
                const float filled = FillDepth(x, y);
                std::memcpy(fillDepth.Row(y) + size_t(x) * 4, &filled, sizeof(filled));
                const float cleared = 0.0f;
                std::memcpy(emptyDepth.Row(y) + size_t(x) * 4, &cleared, sizeof(cleared));
            }
        FillPairs(velocity, [](UINT, UINT, uint16_t& storedX, uint16_t& storedY) { FloatAt(storedX, storedY); });
        FillPairs(halfVelocity, StepsAt);
        FillPairs(unrealVelocity, UnrealAt);
        FillPairs(unreal5Velocity, Unreal5At);
        FillPairs(turnedVelocity, TurnedAt);
        FillPairs(fillVelocity, FillVelocityAt);
        FillPairs(cornerVelocity, CornerVelocityAt);
        FillPairs(smallVelocity, SmallFillAt);
        FillPairs(turnVelocity, TurnVelocityAt);
        FillPairs(turnWhole, [](UINT, UINT, uint16_t& storedX, uint16_t& storedY) {
            storedX = ToHalf(float(kTurnX) / float(kWidth));
            storedY = 0;
        });
        FillPairs(misfitVelocity, MisfitVelocityAt);
        if (!gpu.Begin()) return false;
        for (const Source* source : {&depth, &depth16, &velocity, &halfVelocity, &unrealVelocity, &unreal5Velocity,
                 &turnedVelocity, &ledgeDepth,
                 &fillDepth, &fillVelocity, &cornerVelocity, &smallVelocity, &turnVelocity, &turnWhole, &misfitVelocity,
                 &emptyDepth})
            Upload(gpu.list.Get(), *source);
        return gpu.Finish(false);
    }

    compose::Inputs InputsFor(const live::SceneCapture* scene) const noexcept
    {
        compose::Inputs inputs{};
        inputs.scene = scene;
        inputs.color = image.texture.Get();
        inputs.colorState = D3D12_RESOURCE_STATE_PRESENT;
        return inputs;
    }

    // One presented frame: the picture moves on, the composer records behind it, and the list runs to its end.
    // False when the composer recorded nothing (or the device stopped answering).
    bool Present(const compose::Inputs& inputs, live::FeedFrame& feed)
    {
        Paint(image, frame++, picture, moveX, moveY);
        if (!gpu.Begin()) return false;
        Upload(gpu.list.Get(), image);
        const bool recorded = compose::Record(gpu.list.Get(), inputs, feed);
        return gpu.Finish(recorded) && recorded;
    }
};

// ---------------------------------------------------------------- reading the composer's textures back
// The texels of one of the composer's outputs (both formats take four bytes), rows packed.
struct Texels
{
    std::vector<uint8_t> bytes;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

    float Depth(UINT x, UINT y) const noexcept
    {
        float value = 0.0f;
        std::memcpy(&value, bytes.data() + (size_t(y) * width + x) * 4, sizeof(value));
        return value;
    }
    void Motion(UINT x, UINT y, float& motionX, float& motionY) const noexcept
    {
        uint16_t halves[2]{};
        std::memcpy(halves, bytes.data() + (size_t(y) * width + x) * 4, sizeof(halves));
        motionX = FromHalf(halves[0]);
        motionY = FromHalf(halves[1]);
    }
};

// On a list of its own, after the frame's list has run: the texture is taken from the state FeedFrame promises and
// put back in it.
bool ReadBack(Gpu& gpu, ID3D12Resource* texture, Texels& out, D3D12_RESOURCE_STATES rest = kRead)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    ComPtr<ID3D12Resource> buffer;
    if (!total || rowBytes != desc.Width * 4 || rows != desc.Height
        || !MakeBuffer(gpu.device.Get(), total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, buffer) || !gpu.Begin())
        return false;
    const D3D12_RESOURCE_BARRIER toCopy = Transition(texture, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu.list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = buffer.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    const D3D12_RESOURCE_BARRIER toRest = Transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
    gpu.list->ResourceBarrier(1, &toRest);
    if (!gpu.Finish(false)) return false;

    void* mapped = nullptr;
    const D3D12_RANGE whole{0, static_cast<SIZE_T>(total)};
    if (FAILED(buffer->Map(0, &whole, &mapped)) || !mapped) return false;
    out.bytes.resize(static_cast<size_t>(rowBytes) * rows);
    for (UINT row = 0; row < rows; ++row)
        std::memcpy(out.bytes.data() + static_cast<size_t>(rowBytes) * row,
            static_cast<const uint8_t*>(mapped) + static_cast<size_t>(footprint.Offset) + static_cast<size_t>(row) * footprint.Footprint.RowPitch,
            static_cast<size_t>(rowBytes));
    const D3D12_RANGE nothing{0, 0};
    buffer->Unmap(0, &nothing);
    out.width = static_cast<UINT>(desc.Width);
    out.height = desc.Height;
    out.format = desc.Format;
    return true;
}

// Every texel of a frame's depth against expected(x, y).
template <typename Expected>
bool DepthIs(Gpu& gpu, const live::FeedFrame& feed, UINT width, UINT height, float tolerance, const char* what, Expected expected)
{
    if (feed.width != width || feed.height != height)
    {
        std::printf("%s: the frame is %ux%u, expected %ux%u\n", what, feed.width, feed.height, width, height);
        return false;
    }
    Texels texels;
    if (!feed.depth || !ReadBack(gpu, feed.depth, texels))
    {
        std::printf("%s: the depth could not be read back\n", what);
        return false;
    }
    if (texels.format != DXGI_FORMAT_R32_FLOAT || texels.width != width || texels.height != height)
    {
        std::printf("%s: the depth texture is %ux%u, format %u\n", what, texels.width, texels.height, unsigned(texels.format));
        return false;
    }
    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width; ++x)
        {
            const float value = texels.Depth(x, y), wanted = expected(x, y);
            if (!(std::fabs(value - wanted) <= tolerance))
            {
                std::printf("%s: depth at %u,%u is %.9g, expected %.9g\n", what, x, y, double(value), double(wanted));
                return false;
            }
        }
    return true;
}

// Every texel of a frame's motion against expected(x, y, wantedX, wantedY).
template <typename Expected>
bool MotionIs(Gpu& gpu, const live::FeedFrame& feed, UINT width, UINT height, float tolerance, const char* what, Expected expected)
{
    if (feed.width != width || feed.height != height)
    {
        std::printf("%s: the frame is %ux%u, expected %ux%u\n", what, feed.width, feed.height, width, height);
        return false;
    }
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels))
    {
        std::printf("%s: the motion could not be read back\n", what);
        return false;
    }
    if (texels.format != DXGI_FORMAT_R16G16_FLOAT || texels.width != width || texels.height != height)
    {
        std::printf("%s: the motion texture is %ux%u, format %u\n", what, texels.width, texels.height, unsigned(texels.format));
        return false;
    }
    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f, wantedX = 0.0f, wantedY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            expected(x, y, wantedX, wantedY);
            if (!(std::fabs(motionX - wantedX) <= tolerance) || !(std::fabs(motionY - wantedY) <= tolerance))
            {
                std::printf("%s: motion at %u,%u is %.5f,%.5f, expected %.5f,%.5f\n", what, x, y, double(motionX), double(motionY),
                    double(wantedX), double(wantedY));
                return false;
            }
        }
    return true;
}

struct Flat
{
    float value;
    float operator()(UINT, UINT) const noexcept { return value; }
};

struct Everywhere
{
    float x, y;
    void operator()(UINT, UINT, float& wantedX, float& wantedY) const noexcept
    {
        wantedX = x;
        wantedY = y;
    }
};

// What the half-size target comes to: an output texel reads the velocity texel under it, and a vector in that
// target's pixels is `divide` times as long in the output's.
struct StepsExpected
{
    live_policy::Decode decode;
    UINT divide;   // output texels to one velocity texel, on each axis
    void operator()(UINT x, UINT y, float& wantedX, float& wantedY) const noexcept
    {
        uint16_t storedX = 0, storedY = 0;
        StepsAt(x / divide, y / divide, storedX, storedY);
        live_policy::DecodeValue(decode, FromHalf(storedX), FromHalf(storedY), wantedX, wantedY);
        wantedX *= float(divide);
        wantedY *= float(divide);
    }
};

// The half-size target taken as stored upside down: an output texel reads the velocity texel in the mirrored row.
struct TurnedSteps
{
    live_policy::Decode decode;
    UINT divide;
    void operator()(UINT x, UINT y, float& wantedX, float& wantedY) const noexcept
    {
        uint16_t storedX = 0, storedY = 0;
        StepsAt(x / divide, kHeight / divide - 1 - y / divide, storedX, storedY);
        live_policy::DecodeValue(decode, FromHalf(storedX), FromHalf(storedY), wantedX, wantedY);
        wantedX *= float(divide);
        wantedY *= float(divide);
    }
};

// What the 16-bit unsigned target comes to. The quarter the game never wrote is zero under either decoding that
// fits the rest: one has the marker rule, the other reads a stored zero as a vector the length of the screen.
struct UnrealExpected
{
    live_policy::Decode decode;
    bool five = false;                 // the target as Unreal Engine 5 stores it
    void operator()(UINT x, UINT y, float& wantedX, float& wantedY) const noexcept
    {
        uint16_t storedX = 0, storedY = 0;
        if (five) Unreal5At(x, y, storedX, storedY);
        else UnrealAt(x, y, storedX, storedY);
        wantedX = wantedY = 0.0f;
        if (x >= kWidth / 4)
            live_policy::DecodeValue(decode, float(storedX) / 65535.0f, float(storedY) / 65535.0f, wantedX, wantedY);
    }
};

// The fill's scene composed: the picture's move everywhere, on the distant ground too when the fill is used, and
// nothing on the cockpit.
struct FillExpected
{
    bool used;
    void operator()(UINT x, UINT y, float& wantedX, float& wantedY) const noexcept
    {
        wantedX = kVectorX;
        wantedY = kVectorY;
        if (InCockpit(x, y) || (!used && DistantGround(x, y))) wantedX = wantedY = 0.0f;
    }
};

// The small motion beside a still picture: the game's vectors where it wrote them, nothing filled.
// The picture's move on every texel.
struct EveryExpected
{
    void operator()(UINT, UINT, float& wantedX, float& wantedY) const noexcept
    {
        wantedX = kVectorX;
        wantedY = kVectorY;
    }
};
struct SmallExpected
{
    void operator()(UINT x, UINT y, float& wantedX, float& wantedY) const noexcept
    {
        const bool written = !DistantGround(x, y) && !InCockpit(x, y);
        wantedX = written ? kSmallVectorX : 0.0f;
        wantedY = 0.0f;
    }
};

// Vectors in one corner only, and no fill.
struct CornerExpected
{
    void operator()(UINT x, UINT y, float& wantedX, float& wantedY) const noexcept
    {
        const bool written = x < kCornerSide && y < kCornerSide;
        wantedX = written ? kVectorX : 0.0f;
        wantedY = written ? kVectorY : 0.0f;
    }
};

// The generator's camera (FeedFrame::camera, alpha.18) on the fill's scene: wherever a point lies, the motion it gives
// is the picture's move, within a tenth of a pixel (the far plane, the distant ground the fill wrote, the near ground).
bool CameraMoves(const live::FeedFrame& feed) noexcept
{
    const float* c = feed.camera;
    std::printf("generator camera: known=%d age=%u x' = (%.5f %.5f %.5f %.5f) y' = (%.5f %.5f %.5f %.5f) w = (%.5f %.5f %.5f 1)\n",
        feed.cameraKnown, feed.cameraAge, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10]);
    const UINT columns[] = {8, 256, 500};
    const UINT rows[] = {40, 200, 330, 370};
    for (const UINT y : rows)
        for (const UINT x : columns)
        {
            const float depth = FillDepth(x, y);
            const float ndcX = (float(x) + 0.5f) / float(kWidth) * 2.0f - 1.0f;
            const float ndcY = 1.0f - (float(y) + 0.5f) / float(kHeight) * 2.0f;
            const float w = c[8] * ndcX + c[9] * ndcY + c[10] * depth + 1.0f;
            if (!(w > 1e-4f)) return false;
            const float previousX = (c[0] * ndcX + c[1] * ndcY + c[2] * depth + c[3]) / w;
            const float previousY = (c[4] * ndcX + c[5] * ndcY + c[6] * depth + c[7]) / w;
            const float motionX = (previousX - ndcX) * float(kWidth) / 2.0f;
            const float motionY = -(previousY - ndcY) * float(kHeight) / 2.0f;
            if (!(std::fabs(motionX - kVectorX) < 0.1f && std::fabs(motionY - kVectorY) < 0.1f))
            {
                std::printf("generator camera at %u,%u (depth %.4f): moves %.3f,%.3f, wanted %.1f,%.1f\n", x, y, depth, motionX,
                    motionY, kVectorX, kVectorY);
                return false;
            }
        }
    return true;
}

void ShowFill(const char* what, const compose::FillReport& report) noexcept
{
    std::printf("%s: frames=%u picture=%u fitted=%u held=%u judged=%u used=%u points=%llu kept=%llu miss=%.4f motion=%.3f still=%llu "
        "moved=%llu places=%llu texels=%llu empty=%llu filled=%llu carried=%llu stayed=%llu off=%llu replaced=%llu nearest=%.5f\n",
        what, report.frames,
        report.picture, report.fitted, report.held, report.judged, report.used,
        static_cast<unsigned long long>(report.points), static_cast<unsigned long long>(report.kept), report.miss, report.motion,
        static_cast<unsigned long long>(report.still), static_cast<unsigned long long>(report.moved),
        static_cast<unsigned long long>(report.judgePoints),
        static_cast<unsigned long long>(report.texels), static_cast<unsigned long long>(report.empty),
        static_cast<unsigned long long>(report.filled), static_cast<unsigned long long>(report.carried),
        static_cast<unsigned long long>(report.stayed),
        static_cast<unsigned long long>(report.off), static_cast<unsigned long long>(report.replaced), double(report.nearest));
}

// The carried light's frame (Picture::eLowerStill under the fill's vectors): the game's vectors where it wrote them,
// nothing on the cockpit, the camera's motion on the distant ground's moving upper part, and nothing on its standing
// lower part, but for a few texels there (where the blocks the picture would have come from look alike, or the place
// lies off the picture). Rows within kCarriedBand of the halves' border may be either. `still` and `kept`: the
// standing part's texels, and those of them left at zero.
constexpr UINT kCarriedBorder = kHeight / 2, kCarriedBand = 12;
bool CarriedIs(Gpu& gpu, const live::FeedFrame& feed, uint64_t& still, uint64_t& kept)
{
    still = kept = 0;
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels) || texels.width != kWidth || texels.height != kHeight
        || texels.format != DXGI_FORMAT_R16G16_FLOAT)
    {
        std::printf("a carried light: the motion could not be read back as %ux%u\n", kWidth, kHeight);
        return false;
    }
    for (UINT y = 0; y < kHeight; ++y)
        for (UINT x = 0; x < kWidth; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            const bool filled = std::fabs(motionX - kVectorX) <= 0.1f && std::fabs(motionY - kVectorY) <= 0.1f;
            const bool zero = motionX == 0.0f && motionY == 0.0f;
            bool good = filled;
            if (InCockpit(x, y)) good = zero;
            else if (DistantGround(x, y) && y + kCarriedBand >= kCarriedBorder)
            {
                good = filled || zero;
                if (y >= kCarriedBorder + kCarriedBand)
                {
                    ++still;
                    if (zero) ++kept;
                }
            }
            if (!good)
            {
                std::printf("a carried light: motion at %u,%u is %.5f,%.5f\n", x, y, double(motionX), double(motionY));
                return false;
            }
        }
    return true;
}

// The fast turn past a plain wall under the light check: the turn's motion on the whole wall, also where the picture of
// the frame before shows the same shading in the same place. Rows within kWallBand of the wall's edges may be either:
// the blocks beyond them may look as they did a frame ago by chance. `wall`: the texels looked at.
constexpr UINT kWallBand = 16;
bool WallIs(Gpu& gpu, const live::FeedFrame& feed, uint64_t& wall)
{
    wall = 0;
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels) || texels.width != kWidth || texels.height != kHeight
        || texels.format != DXGI_FORMAT_R16G16_FLOAT)
    {
        std::printf("a plain wall: the motion could not be read back as %ux%u\n", kWidth, kHeight);
        return false;
    }
    for (UINT y = kWallTop + kWallBand; y < kWallBottom - kWallBand; ++y)
        for (UINT x = 0; x < kWidth; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            ++wall;
            if (std::fabs(motionX + float(kTurnX)) <= 2.0f && std::fabs(motionY) <= 2.0f) continue;
            std::printf("a plain wall: motion at %u,%u is %.5f,%.5f\n", x, y, double(motionX), double(motionY));
            return false;
        }
    return true;
}

// The disagreeing scene composed under CameraMotion `mode`: the picture's move everywhere, nothing on the cockpit;
// on the patch its half move ("game"), the camera's motion ("all"), or either ("judged", `replaced` counts the
// camera's); on the figure its own next to nothing ("game"; "judged" away from its edge, where the picture of the
// frame before mixes it with the moving ground around it) or the camera's motion ("all").
constexpr UINT kFigureBand = 8;
bool MisfitIs(Gpu& gpu, const live::FeedFrame& feed, live_policy::CameraMotion mode, uint64_t& replaced)
{
    replaced = 0;
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels) || texels.width != kWidth || texels.height != kHeight
        || texels.format != DXGI_FORMAT_R16G16_FLOAT)
    {
        std::printf("camera motion %s: the motion could not be read back as %ux%u\n", live_policy::CameraMotionName(mode), kWidth,
            kHeight);
        return false;
    }
    const bool all = mode == live_policy::CameraMotion::eAll, judged = mode == live_policy::CameraMotion::eJudged;
    for (UINT y = 0; y < kHeight; ++y)
        for (UINT x = 0; x < kWidth; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            const bool camera = std::fabs(motionX - kVectorX) <= 0.1f && std::fabs(motionY - kVectorY) <= 0.1f;
            bool good = camera;
            if (InCockpit(x, y)) good = motionX == 0.0f && motionY == 0.0f;
            else if (InPatch(x, y))
            {
                const bool own = std::fabs(motionX - 0.5f * kVectorX) <= 0.1f && std::fabs(motionY - 0.5f * kVectorY) <= 0.1f;
                good = all ? camera : judged ? camera || own : own;
                if (judged && camera) ++replaced;
            }
            else if (InFigure(x, y))
            {
                const bool own = std::fabs(motionX - kFigureVectorX) <= 0.01f && motionY == 0.0f;
                const bool edge = x < kFigureLeft + kFigureBand || x + kFigureBand >= kFigureRight || y < kFigureTop + kFigureBand
                    || y + kFigureBand >= kFigureBottom;
                good = all ? camera : judged && edge ? camera || own : own;
            }
            if (!good)
            {
                std::printf("camera motion %s: motion at %u,%u is %.5f,%.5f\n", live_policy::CameraMotionName(mode), x, y,
                    double(motionX), double(motionY));
                return false;
            }
        }
    return true;
}

// The picture camera around a figure that stands still on the screen (Picture::eFigureStill, a game's interface): the
// camera's motion everywhere else, and nothing on the figure, but for a few texels of it (where the blocks the picture
// would have come from look alike). Within kStandingBand of the figure's edge either will do: the picture of the frame
// before mixes the figure with the moving ground there. `inside` and `kept`: the figure's texels away from its edge,
// and those of them left at zero.
constexpr UINT kStandingBand = 12;
bool StandingFigureIs(Gpu& gpu, const live::FeedFrame& feed, uint64_t& inside, uint64_t& kept)
{
    inside = kept = 0;
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels) || texels.width != kWidth || texels.height != kHeight
        || texels.format != DXGI_FORMAT_R16G16_FLOAT)
    {
        std::printf("a standing figure: the motion could not be read back as %ux%u\n", kWidth, kHeight);
        return false;
    }
    for (UINT y = 0; y < kHeight; ++y)
        for (UINT x = 0; x < kWidth; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            const bool camera = std::fabs(motionX - kVectorX) <= 0.1f && std::fabs(motionY - kVectorY) <= 0.1f;
            const bool zero = motionX == 0.0f && motionY == 0.0f;
            const bool around = x + kStandingBand >= kFigureLeft && x < kFigureRight + kStandingBand && y + kStandingBand >= kFigureTop
                && y < kFigureBottom + kStandingBand;
            const bool within = x >= kFigureLeft + kStandingBand && x + kStandingBand < kFigureRight && y >= kFigureTop + kStandingBand
                && y + kStandingBand < kFigureBottom;
            if (within)
            {
                ++inside;
                if (zero) ++kept;
            }
            if (!(around ? camera || zero : camera))
            {
                std::printf("a standing figure: motion at %u,%u is %.5f,%.5f\n", x, y, double(motionX), double(motionY));
                return false;
            }
        }
    return true;
}

// The bands: each its own motion to a tenth of a pixel, but within kBandEdge rows of where two meet, where either may be
// given (the picture of the frame before mixes them there). What scrolled in since the frame before was not in that
// picture, which cannot tell whose it is: there it is one of the bands' motions, and never something between them.
constexpr UINT kBandEdge = 16;
bool BandsAre(Gpu& gpu, const live::FeedFrame& feed)
{
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels) || texels.width != kWidth || texels.height != kHeight
        || texels.format != DXGI_FORMAT_R16G16_FLOAT)
    {
        std::printf("the bands: the motion could not be read back as %ux%u\n", kWidth, kHeight);
        return false;
    }
    for (UINT y = 0; y < kHeight; ++y)
    {
        const UINT within = y % kBandRows;
        const bool edge = (y >= kBandRows && within < kBandEdge) || (y < 2 * kBandRows && within + kBandEdge >= kBandRows);
        for (UINT x = 0; x < kWidth && !edge; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            bool right = std::fabs(motionX + float(BandMove(y))) <= 0.1f;
            if (int(x) < BandMove(y))
                for (const int move : kBandMoves) right = right || std::fabs(motionX + float(move)) <= 0.1f;
            if (!right || !(std::fabs(motionY) <= 0.1f))
            {
                std::printf("the bands: motion at %u,%u is %.5f,%.5f, expected %d,0\n", x, y, double(motionX), double(motionY),
                    -BandMove(y));
                return false;
            }
        }
    }
    return true;
}

// The panel's frame with the camera turning back (Picture::ePanel): the turned-back camera's motion everywhere around
// the panel, and nothing on the panel's left and lower edges, but for a few texels there (where a block of the picture is
// nearly as dark). This frame's motion comes to those edges from inside the panel, where its one shade tells nothing;
// only the frames that turned the other way could. Within kStandingBand outside the panel, and elsewhere on it, either
// will do. `edge` and `kept`: the texels of those two edges, and those of them left at zero.
bool PanelIs(Gpu& gpu, const live::FeedFrame& feed, uint64_t& edge, uint64_t& kept)
{
    edge = kept = 0;
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels) || texels.width != kWidth || texels.height != kHeight
        || texels.format != DXGI_FORMAT_R16G16_FLOAT)
    {
        std::printf("a panel: the motion could not be read back as %ux%u\n", kWidth, kHeight);
        return false;
    }
    for (UINT y = 0; y < kHeight; ++y)
        for (UINT x = 0; x < kWidth; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            const bool camera = std::fabs(motionX + kVectorX) <= 0.1f && std::fabs(motionY + kVectorY) <= 0.1f;
            const bool zero = motionX == 0.0f && motionY == 0.0f;
            const bool around = x + kStandingBand >= kPanelLeft && x < kPanelRight + kStandingBand && y + kStandingBand >= kPanelTop
                && y < kPanelBottom + kStandingBand;
            // Two texels in from the edge (one of the luma's), out to what the motion reaches; clear of the corners the
            // other two edges have a part in.
            const bool left = x >= kPanelLeft + 2 && x < kPanelLeft + 6 && y >= kPanelTop + 12 && y + 12 < kPanelBottom;
            const bool lower = y + 4 >= kPanelBottom && y + 2 < kPanelBottom && x >= kPanelLeft + 12 && x + 12 < kPanelRight;
            if (left || lower)
            {
                ++edge;
                if (zero) ++kept;
            }
            if (!(around ? camera || zero : camera))
            {
                std::printf("a panel: motion at %u,%u is %.5f,%.5f\n", x, y, double(motionX), double(motionY));
                return false;
            }
        }
    return true;
}

// The panel's left edge alone, one luma texel in: its texels, and those of them left at zero.
bool PanelEdge(Gpu& gpu, const live::FeedFrame& feed, uint64_t& edge, uint64_t& kept)
{
    edge = kept = 0;
    Texels texels;
    if (!feed.motion || !ReadBack(gpu, feed.motion, texels) || texels.width != kWidth || texels.height != kHeight
        || texels.format != DXGI_FORMAT_R16G16_FLOAT)
        return false;
    for (UINT y = kPanelTop + 12; y + 12 < kPanelBottom; ++y)
        for (UINT x = kPanelLeft + 2; x < kPanelLeft + 4; ++x)
        {
            float motionX = 0.0f, motionY = 0.0f;
            texels.Motion(x, y, motionX, motionY);
            ++edge;
            if (motionX == 0.0f && motionY == 0.0f) ++kept;
        }
    return true;
}

bool Empty(const live::FeedFrame& feed) noexcept
{
    return !feed.depth && !feed.motion && !feed.width && !feed.height && !feed.sceneDepth && !feed.sceneMotion && !feed.reversedKnown
        && !feed.reversed;
}

int Find(const live_policy::Hypothesis* hypotheses, uint32_t count, const char* name) noexcept
{
    for (uint32_t index = 0; index < count; ++index)
    {
        char text[32]{};
        live_policy::DescribeHypothesis(hypotheses[index], text, sizeof(text));
        if (!std::strcmp(text, name)) return int(index);
    }
    return -1;
}

// Runs `frames` audited frames against a capture and hands what comes back to `audit`. The first frame has nothing
// to be compared with; every later one brings back one pair, and it is back by the time its list has run. Every
// grid point is either compared or left out for holding nothing either way up (`wantedNoData` of them).
bool Learn(Game& game, const live::SceneCapture& capture, const live_policy::Hypothesis* hypotheses, uint32_t count, int frames,
    uint32_t wantedNoData, live_policy::Audit& audit, uint32_t& pairs, uint32_t& provenAfter)
{
    compose::Inputs inputs = game.InputsFor(&capture);
    inputs.audit = true;
    inputs.hypotheses = hypotheses;
    inputs.hypothesisCount = count;
    pairs = provenAfter = 0;
    compose::ResetHistory();
    live_policy::AuditPair last{};
    for (int index = 0; index < frames; ++index)
    {
        live::FeedFrame feed{};
        if (!game.Present(inputs, feed))
        {
            std::printf("audited frame %d was not recorded\n", index);
            return false;
        }
        live_policy::AuditPair collected[8]{};
        const uint32_t got = compose::Collect(collected, 8);
        if (got != (index ? 1u : 0u))
        {
            std::printf("audited frame %d brought back %u pairs\n", index, got);
            return false;
        }
        if (!got) continue;
        last = collected[0];
        if (last.samples + last.noData != kSamples || last.noData != wantedNoData)
        {
            std::printf("audited frame %d: %u sample points compared and %u left out (expected %u and %u)\n", index, last.samples,
                last.noData, kSamples - wantedNoData, wantedNoData);
            return false;
        }
        ++pairs;
        if (audit.Add(last) == live_policy::AuditState::eProven && !provenAfter) provenAfter = pairs;
    }
    std::printf("last pair: samples=%u no_data=%u still=%llu\n", last.samples, last.noData, static_cast<unsigned long long>(last.still));
    for (uint32_t index = 0; index < count; ++index)
    {
        char name[32]{};
        live_policy::DescribeHypothesis(hypotheses[index], name, sizeof(name));
        std::printf("  %-18s %llu\n", name, static_cast<unsigned long long>(last.warped[index]));
    }
    return true;
}

// One frame, and how many pairs were back after it.
bool PairsAfter(Game& game, const compose::Inputs& inputs, uint32_t& got)
{
    live::FeedFrame feed{};
    if (!game.Present(inputs, feed)) return false;
    live_policy::AuditPair collected[8]{};
    got = compose::Collect(collected, 8);
    return true;
}

int Checks(Game& game)
{
    Gpu& gpu = game.gpu;
    live::FeedFrame feed{};
    live::FeedFrame dirty{};
    dirty.width = dirty.height = 7;
    dirty.sceneDepth = dirty.sceneMotion = dirty.reversedKnown = dirty.reversed = true;
    live_policy::AuditPair spare[8]{};

    // ---- creation
    if (compose::Created()) return Fail("Created() before Create");
    feed = dirty;
    if (compose::Record(gpu.list.Get(), game.InputsFor(nullptr), feed) || !Empty(feed)) return Fail("Record before Create");
    const char* why = "";
    if (compose::Create(nullptr, why) || !why || !*why) return Fail("Create without a device");
    if (!compose::Create(gpu.device.Get(), why))
    {
        std::printf("Create: %s\n", why ? why : "");
        return Fail("Create");
    }
    if (!compose::Created() || !compose::Create(gpu.device.Get(), why)) return Fail("Create on the device it already has");

    live::SceneCapture scene{};
    scene.depth = game.depth.texture.Get();
    scene.depthRead = DXGI_FORMAT_R32_FLOAT;
    scene.depthWidth = kWidth;
    scene.depthHeight = kHeight;
    scene.depthFresh = true;
    scene.velocity = game.velocity.texture.Get();
    scene.velocityFormat = DXGI_FORMAT_R16G16_FLOAT;
    scene.velocityWidth = kWidth;
    scene.velocityHeight = kHeight;
    scene.velocityFresh = true;

    // ---- a float target: the audit finds the one decoding that fits
    live_policy::Hypothesis floats[live_policy::kMaxHypotheses]{};
    const uint32_t floatCount = live_policy::BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, floats);
    if (floatCount != 24) return Fail("twenty-four hypotheses for a float target");
    live_policy::Audit audit;
    audit.Start(floatCount);
    uint32_t pairs = 0, provenAfter = 0;
    if (!Learn(game, scene, floats, floatCount, kLearnFrames, 0, audit, pairs, provenAfter)) return Fail("learning from the float target");
    char best[32]{};
    live_policy::DescribeHypothesis(floats[audit.Best()], best, sizeof(best));
    std::printf("float target: %u pairs, proven after %u, best %s at %.3f of \"nothing moved\"\n", pairs, provenAfter, best,
        audit.BestRatio());
    if (pairs != uint32_t(kLearnFrames - 1)) return Fail("one pair for every frame after the first");
    if (audit.State() != live_policy::AuditState::eProven) return Fail("the float target's decoding was not proven");
    if (std::strcmp(best, "plain/uv/x-/y+")) return Fail("the float target: the wrong decoding was proven");
    if (provenAfter != live_policy::kMinAuditPairs) return Fail("the float target: proof took more pairs than the policy asks for");
    if (audit.Skipped() || audit.Losses()) return Fail("the float target: pairs were skipped, or the proof was lost again");
    // Only the sample points whose source lies off the image cost it anything: one column and one row of the grid.
    if (!(audit.BestRatio() < 0.2)) return Fail("the right decoding should cost next to nothing");
    const live_policy::Hypothesis proven = floats[audit.Best()];

    // ---- what the composer writes with it
    compose::Inputs decoded = game.InputsFor(&scene);
    decoded.motion = live_policy::MotionSource::eVelocity;
    decoded.decode = live_policy::DecodeOf(proven, kWidth, kHeight);
    compose::Inputs flat = game.InputsFor(&scene);
    flat.depth = live_policy::DepthMode::eBlank;
    const Everywhere moved{kVectorX, kVectorY}, unmoved{0.0f, 0.0f};

    // The promise to a seat: a frame's textures are left alone for the two frames after it. The first frame is read
    // back only when two more have run.
    live::FeedFrame first{}, second{}, third{}, fourth{};
    if (!game.Present(decoded, first) || !game.Present(flat, second) || !game.Present(flat, third)) return Fail("three frames in a row");
    if (!first.depth || !first.motion || first.depth == second.depth || first.depth == third.depth || second.depth == third.depth
        || first.motion == second.motion || first.motion == third.motion || second.motion == third.motion)
        return Fail("three frames in a row need three pairs of textures");
    if (!first.sceneDepth || !first.sceneMotion || first.reversedKnown || first.reversed)
        return Fail("what the decoded frame says of itself");
    if (!DepthIs(gpu, first, kWidth, kHeight, 0.0f, "scene depth, two frames on", SceneDepth)
        || !MotionIs(gpu, first, kWidth, kHeight, 0.01f, "decoded motion, two frames on", moved))
        return Fail("the decoded frame");
    if (second.sceneDepth || second.sceneMotion || !DepthIs(gpu, second, kWidth, kHeight, 0.0f, "blank depth", Flat{1.0f})
        || !MotionIs(gpu, second, kWidth, kHeight, 0.0f, "zero motion", unmoved))
        return Fail("the blank frame");
    if (!game.Present(flat, fourth) || fourth.depth != first.depth || fourth.motion != first.motion)
        return Fail("the fourth frame takes the first one's textures again");
    if (compose::Collect(spare, 8)) return Fail("frames without the audit brought sums back");

    // A flat far plane is 0 for a game known to draw its depth reversed, 1 otherwise.
    live::SceneCapture reversed = scene;
    reversed.reversedKnown = reversed.reversed = true;
    compose::Inputs flatReversed = flat;
    flatReversed.scene = &reversed;
    if (!game.Present(flatReversed, feed) || feed.sceneDepth || !feed.reversedKnown || !feed.reversed
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "blank depth of a reversed game", Flat{0.0f}))
        return Fail("a reversed game's far plane");
    live::SceneCapture forward = scene;
    forward.reversedKnown = true;
    compose::Inputs flatForward = flat;
    flatForward.scene = &forward;
    if (!game.Present(flatForward, feed) || feed.sceneDepth || !feed.reversedKnown || feed.reversed
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "blank depth of a forward game", Flat{1.0f}))
        return Fail("a forward game's far plane");

    // Zero vectors on request, beside the scene's depth.
    compose::Inputs zero = game.InputsFor(&scene);
    if (!game.Present(zero, feed) || !feed.sceneDepth || feed.sceneMotion
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "scene depth beside zero motion", SceneDepth)
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.0f, "zero motion on request", unmoved))
        return Fail("zero motion on request");

    // A velocity copy that was not written for this frame bends nothing.
    live::SceneCapture stale = scene;
    stale.velocityFresh = false;
    compose::Inputs staleDecoded = decoded;
    staleDecoded.scene = &stale;
    if (!game.Present(staleDecoded, feed) || !feed.sceneDepth || feed.sceneMotion
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.0f, "motion from a stale velocity copy", unmoved))
        return Fail("a stale velocity copy");
    stale.depthFresh = false;
    stale.reversedKnown = stale.reversed = true;
    stale.depthWidth = stale.velocityWidth = UINT32_MAX; // no inspection of either retained allocation
    if (!game.Present(staleDecoded, feed) || feed.sceneDepth || feed.sceneMotion || feed.reversedKnown
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "no stale depth", Flat{1.0f}))
        return Fail("retained depth reached the generator");
    // A missing capture keeps its allocation, deliberately oversized and carrying the
    // wrong direction. Read both generated planes, including the mirrored presentation copy.
    for (bool inverted : {false, true}) {
        compose::Inputs gap = staleDecoded;
        gap.screenFlipped = true;
        gap.blankEncoding = {true, inverted};
        stale.reversed = !inverted;
        const Flat farPlane{inverted ? 0.0f : 1.0f};
        if (!game.Present(gap, feed) || feed.sceneDepth || feed.sceneMotion || !feed.reversedKnown
            || feed.reversed != inverted || !feed.screenDepth
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "gap far plane", farPlane))
            return Fail("depth gap convention or pixels");
        live::FeedFrame screen = feed;
        screen.depth = feed.screenDepth;
        if (!DepthIs(gpu, screen, kWidth, kHeight, 0.0f, "mirrored gap far plane", farPlane))
            return Fail("mirrored depth gap pixels");
        gap.scene = inverted ? &forward : &reversed;
        if (!game.Present(gap, feed) || !feed.sceneDepth || !feed.reversedKnown || feed.reversed == inverted
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "fresh depth wins", SceneDepth))
            return Fail("blank convention overrode current depth");
    }
    std::printf("FG depth: both far planes, mirrored copies and fresh depth passed\n");
    stale = scene;
    stale.velocityFresh = false;

    live::SceneCapture padded = scene;
    padded.depthLeft = 13;
    padded.depthTop = 7;
    padded.velocityLeft = 9;
    padded.velocityTop = 6;
    padded.depthWidth = padded.velocityWidth = kHalfWidth;
    padded.depthHeight = padded.velocityHeight = kHalfHeight;
    compose::Inputs region = decoded;
    region.scene = &padded;
    region.colorLeft = 8;
    region.colorTop = 12;
    region.colorWidth = kHalfWidth;
    region.colorHeight = kHalfHeight;
    region.audit = true;
    region.hypotheses = floats;
    region.hypothesisCount = floatCount;
    if (!game.Present(region, feed) || !feed.sceneDepth || !feed.sceneMotion
        || !DepthIs(gpu, feed, kHalfWidth, kHalfHeight, 0.0f, "active depth origin",
            [](UINT x, UINT y) { return SceneDepth(x + 13, y + 7); }))
        return Fail("independent depth, colour and vector rectangles");
    std::printf("SceneFeed regions: retained copies excluded, nonzero independent origins checked\n");
    compose::ResetHistory();

    // A velocity target of half the size: read at the matching place, and its pixels made the output's.
    live::SceneCapture halved = scene;
    halved.velocity = game.halfVelocity.texture.Get();
    halved.velocityWidth = kHalfWidth;
    halved.velocityHeight = kHalfHeight;
    compose::Inputs halfDecoded = decoded;
    halfDecoded.scene = &halved;
    halfDecoded.decode = live_policy::DecodeOf(proven, kHalfWidth, kHalfHeight);
    if (!game.Present(halfDecoded, feed) || !feed.sceneMotion
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "motion from a half-size target", StepsExpected{halfDecoded.decode, 2})
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "scene depth beside a half-size target", SceneDepth))
        return Fail("a half-size velocity target");
    // Scene targets stored upside down are written the right way up: an output texel takes its depth and its vector
    // from the mirrored row.
    compose::Inputs turned = halfDecoded;
    turned.depthFlipped = true;
    turned.decode.flipped = 1;
    if (!game.Present(turned, feed) || !feed.sceneDepth || !feed.sceneMotion
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "depth stored upside down", [](UINT x, UINT y) { return SceneDepth(x, kHeight - 1 - y); })
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "motion stored upside down", TurnedSteps{halfDecoded.decode, 2}))
        return Fail("scene targets stored upside down");
    // Each on its own word: the depth turned and the vectors not, and the other way round.
    compose::Inputs depthTurned = halfDecoded;
    depthTurned.depthFlipped = true;
    if (!game.Present(depthTurned, feed)
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "depth alone upside down", [](UINT x, UINT y) { return SceneDepth(x, kHeight - 1 - y); })
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "motion beside a turned depth", StepsExpected{halfDecoded.decode, 2}))
        return Fail("a depth stored upside down beside upright vectors");
    compose::Inputs motionTurned = halfDecoded;
    motionTurned.decode.flipped = 1;
    if (!game.Present(motionTurned, feed)
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "depth beside turned vectors", SceneDepth)
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "motion alone upside down", TurnedSteps{halfDecoded.decode, 2}))
        return Fail("vectors stored upside down beside an upright depth");
    // The marker rule: a stored x of exactly zero is no vector at all, whatever y holds.
    compose::Inputs halfMarked = halfDecoded;
    halfMarked.decode.marker = 1;
    if (!game.Present(halfMarked, feed)
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "motion under the marker rule", StepsExpected{halfMarked.decode, 2}))
        return Fail("the marker rule");

    // No depth capture: the output takes the velocity target's size, and its depth is the flat far plane.
    live::SceneCapture bare{};
    bare.velocity = game.halfVelocity.texture.Get();
    bare.velocityFormat = DXGI_FORMAT_R16G16_FLOAT;
    bare.velocityWidth = kHalfWidth;
    bare.velocityHeight = kHalfHeight;
    bare.velocityFresh = true;
    compose::Inputs bareDecoded = halfDecoded;
    bareDecoded.scene = &bare;
    if (!game.Present(bareDecoded, feed) || feed.sceneDepth || !feed.sceneMotion
        || !DepthIs(gpu, feed, kHalfWidth, kHalfHeight, 0.0f, "depth without a capture", Flat{1.0f})
        || !MotionIs(gpu, feed, kHalfWidth, kHalfHeight, 0.01f, "motion at the velocity target's size", StepsExpected{halfDecoded.decode, 1}))
        return Fail("a frame without a depth capture");

    // A 16-bit depth copy is read through its own view; the values are the game's.
    live::SceneCapture shallow = scene;
    shallow.depth = game.depth16.texture.Get();
    shallow.depthRead = DXGI_FORMAT_R16_UNORM;
    compose::Inputs shallowDecoded = decoded;
    shallowDecoded.scene = &shallow;
    if (!game.Present(shallowDecoded, feed) || !feed.sceneDepth
        || !DepthIs(gpu, feed, kWidth, kHeight, 1e-6f, "16-bit depth", [](UINT x, UINT y) { return float(Depth16(x, y)) / 65535.0f; })
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "decoded motion beside 16-bit depth", moved))
        return Fail("a 16-bit depth copy");

    // Nothing captured at all: the image's size, a flat far plane, zero vectors.
    compose::Inputs sceneless = game.InputsFor(nullptr);
    sceneless.motion = live_policy::MotionSource::eVelocity;
    sceneless.decode = decoded.decode;
    if (!game.Present(sceneless, feed) || feed.sceneDepth || feed.sceneMotion
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "depth without a scene", Flat{1.0f})
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.0f, "motion without a scene", unmoved))
        return Fail("a frame without a scene");

    // ---- what the audit compares with what
    compose::Inputs audited = game.InputsFor(&scene);
    audited.audit = true;
    audited.hypotheses = floats;
    audited.hypothesisCount = floatCount;
    compose::Inputs unaudited = audited;
    unaudited.audit = false;
    compose::Inputs auditedStale = audited;
    auditedStale.scene = &stale;
    compose::Inputs blind = audited;
    blind.color = nullptr;
    uint32_t got = 0;
    compose::ResetHistory();
    if (!PairsAfter(game, audited, got) || got != 0) return Fail("a first audited frame has nothing to be compared with");
    if (!PairsAfter(game, audited, got) || got != 1) return Fail("the second audited frame is compared with the first");
    compose::ResetHistory();
    if (!PairsAfter(game, audited, got) || got != 0) return Fail("ResetHistory did not drop the previous image");
    if (!PairsAfter(game, audited, got) || got != 1) return Fail("the audit did not pick up again after ResetHistory");
    if (!PairsAfter(game, unaudited, got) || got != 0) return Fail("a frame without the audit brought sums back");
    if (!PairsAfter(game, audited, got) || got != 0) return Fail("a frame was compared across one the audit did not see");
    if (!PairsAfter(game, auditedStale, got) || got != 0) return Fail("a frame was compared with vectors written for an earlier one");
    if (!PairsAfter(game, audited, got) || got != 1) return Fail("the audit did not pick up again after a stale velocity copy");
    // Sums on their way back when the history is reset belong to what the caller let go of.
    if (!game.Present(audited, feed)) return Fail("an audited frame");
    compose::ResetHistory();
    if (compose::Collect(spare, 8)) return Fail("ResetHistory left sums to be collected");
    // A list that was recorded and never run: its luma is nobody's previous frame.
    if (!PairsAfter(game, audited, got) || got != 0) return Fail("the frame after ResetHistory");
    if (!gpu.Begin() || !compose::Record(gpu.list.Get(), audited, feed) || FAILED(gpu.list->Close())) return Fail("recording a list that never runs");
    if (!PairsAfter(game, audited, got) || got != 0) return Fail("a frame was compared with one whose list never ran");
    if (!PairsAfter(game, audited, got) || got != 1) return Fail("the audit did not pick up again after a list that never ran");
    // Without an image there is nothing to compare, and the frame is composed all the same.
    if (!PairsAfter(game, blind, got) || got != 0) return Fail("an audited frame without an image");

    {
        live::SceneCapture both = halved;
        both.velocityKey = 201;
        both.otherVelocity = {game.velocity.texture.Get(),202,kWidth,kHeight,DXGI_FORMAT_R16G16_FLOAT};
        compose::Inputs concurrent = audited;
        concurrent.scene = &both;
        compose::ResetHistory();
        if (!PairsAfter(game,concurrent,got) || got) return Fail("alternative compared without history");
        if (!game.Present(concurrent,feed) || compose::Collect(spare,8) != 2) return Fail("two motion readings");
        if (spare[0].alternative || !spare[1].alternative || spare[0].velocityKey != 201 || spare[1].velocityKey != 202
            || spare[1].velocityWidth != kWidth || spare[1].samples != kSamples || spare[0].samples != kSamples
            || spare[0].still != spare[1].still || !spare[0].still) return Fail("paired motion identity or common luma");
        const int uv = Find(floats,floatCount,"plain/uv/x-/y+");
        if (uv < 0 || spare[1].warped[uv] * 5 >= spare[1].still || spare[0].warped[uv] <= spare[1].warped[uv]) return Fail("alternate reading cannot explain motion");
        std::printf("parallel motion: %u samples, shared still cost %llu, other cost %llu\n",spare[1].samples,
            static_cast<unsigned long long>(spare[1].still),static_cast<unsigned long long>(spare[1].warped[uv]));
        both.otherVelocity.width++;
        if (!PairsAfter(game,concurrent,got) || got != 1) return Fail("invalid alternative polluted primary");
        both.otherVelocity.width--;
        both.velocityFresh = false;
        if (!PairsAfter(game,concurrent,got) || got != 0) return Fail("stale primary admitted a comparison");
    }
    // A float target that stores nothing in places, and no hypothesis with a marker rule: only texels with both
    // values exactly zero hold nothing (one in sixteen; one in four with an x of zero). A point is left out only
    // when the texel in the mirrored row holds nothing too, and on this target that is never so: a rule that took
    // an x of zero alone for nothing would leave out a quarter of the grid.
    live_policy::Audit scratch;
    scratch.Start(floatCount);
    if (!Learn(game, halved, floats, floatCount, 3, 0, scratch, pairs, provenAfter)) return Fail("the half-size target's sums");

    // ---- a velocity target stored upside down. The upper half of the picture moves and the lower half stands still,
    // so a reading that takes the vectors from the wrong half bends what is still and leaves what moved.
    game.picture = Picture::eLowerStill;
    live::SceneCapture turnedScene = scene;
    turnedScene.velocity = game.turnedVelocity.texture.Get();
    audit.Start(floatCount, floats);
    // The texture's upper rows hold nothing, but their mirrored rows do: no grid point is left out.
    if (!Learn(game, turnedScene, floats, floatCount, 20, 0, audit, pairs, provenAfter))
        return Fail("learning from the target stored upside down");
    live_policy::DescribeHypothesis(floats[audit.Best()], best, sizeof(best));
    std::printf("upside-down target: %u pairs, proven after %u, best %s at %.3f of \"nothing moved\", way up %s\n", pairs, provenAfter,
        best, audit.BestRatio(), audit.FlipKnown() ? "known" : "open");
    if (audit.State() != live_policy::AuditState::eProven) return Fail("the upside-down target's decoding was not proven");
    if (std::strcmp(best, "plain/uv/x-/y+/flip")) return Fail("the upside-down target: the wrong decoding was proven");
    if (provenAfter != live_policy::kMinAuditPairs) return Fail("the upside-down target: proof took more pairs than the policy asks for");
    if (!audit.FlipKnown() || audit.Turns() || audit.Losses()) return Fail("the upside-down target: which way up it is should come with the proof");
    if (!(audit.BestRatio() < 0.2)) return Fail("the upside-down target: the right decoding should cost next to nothing");
    const int uprightIndex = Find(floats, floatCount, "plain/uv/x-/y+");
    if (uprightIndex < 0 || !(audit.Ratio(uint32_t(uprightIndex)) > 0.9))
        return Fail("the upright reading of an upside-down target should be no better than \"nothing moved\"");
    compose::Inputs turnedDecoded = game.InputsFor(&turnedScene);
    turnedDecoded.motion = live_policy::MotionSource::eVelocity;
    turnedDecoded.decode = live_policy::DecodeOf(floats[audit.Best()], kWidth, kHeight);
    turnedDecoded.depthFlipped = true;
    if (!game.Present(turnedDecoded, feed) || !feed.sceneMotion
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "motion from the target stored upside down",
            [](UINT, UINT y, float& wantedX, float& wantedY) {
                wantedX = y < kHeight / 2 ? kVectorX : 0.0f;
                wantedY = y < kHeight / 2 ? kVectorY : 0.0f;
            })
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "depth beside it", [](UINT x, UINT y) { return SceneDepth(x, kHeight - 1 - y); }))
        return Fail("a frame from targets stored upside down");
    game.picture = Picture::eMoving;

    // ---- which way up the depth is: the image's luma step at the depth's edges, the depth read both ways
    game.picture = Picture::eLedge;
    live::SceneCapture ledge{};
    ledge.depth = game.ledgeDepth.texture.Get();
    ledge.depthRead = DXGI_FORMAT_R32_FLOAT;
    ledge.depthWidth = kWidth;
    ledge.depthHeight = kHeight;
    ledge.depthFresh = true;
    ledge.reversedKnown = ledge.reversed = true;
    compose::Inputs measuring = game.InputsFor(&ledge);
    measuring.orient = true;
    {
        auto competing = ledge;
        competing.depth = game.depth.texture.Get();
        competing.depthKey = 101;
        competing.otherDepth = {ledge.depth,102,kWidth,kHeight,ledge.depthRead,true};
        auto compare = measuring;
        compare.scene = &competing;
        if (!game.Present(compare,feed) || compose::Collect(spare,8) != 2) return Fail("two depth readings");
        if (spare[0].depthKey != 101 || spare[1].depthKey != 102 || !spare[1].alternative || spare[1].compared
            || !spare[1].orient.edges[0] || !spare[1].orient.steps[0]) return Fail("alternate depth edge evidence");
        std::printf("parallel depth: %u edges, primary steps %u, other steps %u\n",spare[1].orient.edges[0],
            spare[0].orient.steps[0],spare[1].orient.steps[0]);
    }
    const uint32_t kColumns = kHalfWidth / live_policy::kAuditStride;
    const auto measured = [&](const compose::Inputs& inputs, const char* what) {
        live_policy::AuditPair collected[8]{};
        compose::ResetHistory();
        if (!game.Present(inputs, feed)) return false;
        if (compose::Collect(collected, 8) != 1 || collected[0].compared)
        {
            std::printf("%s: one set of sums that compared no readings was expected\n", what);
            return false;
        }
        const live_policy::OrientSums& sums = collected[0].orient;
        std::printf("%s: edges as stored %u (luma steps %u), mirrored %u (luma steps %u)\n", what, sums.edges[0], sums.steps[0],
            sums.edges[1], sums.steps[1]);
        // One row of the grid has the edge either way up. As stored it lies on the picture's edge, mirrored on nothing.
        const uint32_t step = uint32_t(kLedgeAbove - kLedgeBelow);
        return sums.edges[0] == kColumns && sums.edges[1] == kColumns && sums.steps[0] >= kColumns * (step - 2)
            && sums.steps[0] <= kColumns * (step + 2) && sums.steps[1] <= kColumns * 2;
    };
    if (!measured(measuring, "the ledge, depth reversed")) return Fail("the depth's edges against the image's");
    // A depth that runs the other way has the same edges.
    live::SceneCapture ledgeForward = ledge;
    ledgeForward.reversed = false;
    compose::Inputs measuringForward = measuring;
    measuringForward.scene = &ledgeForward;
    if (!measured(measuringForward, "the ledge, depth forward")) return Fail("the edges of a depth that runs forward");
    // Nothing is measured without knowing which end of the depth is far, on a depth kept from an earlier frame, on a
    // blank depth, or unasked.
    live::SceneCapture ledgeUnknown = ledge;
    ledgeUnknown.reversedKnown = ledgeUnknown.reversed = false;
    compose::Inputs unmeasured = measuring;
    unmeasured.scene = &ledgeUnknown;
    uint32_t sums = 0;
    if (!PairsAfter(game, unmeasured, sums) || sums != 0) return Fail("edges measured on a depth of unknown direction");
    live::SceneCapture ledgeStale = ledge;
    ledgeStale.depthFresh = false;
    unmeasured.scene = &ledgeStale;
    if (!PairsAfter(game, unmeasured, sums) || sums != 0) return Fail("edges measured on a depth kept from an earlier frame");
    unmeasured = measuring;
    unmeasured.depth = live_policy::DepthMode::eBlank;
    if (!PairsAfter(game, unmeasured, sums) || sums != 0) return Fail("edges measured on a blank depth");
    unmeasured = measuring;
    unmeasured.orient = false;
    if (!PairsAfter(game, unmeasured, sums) || sums != 0) return Fail("edges measured unasked");
    game.picture = Picture::eMoving;
    compose::ResetHistory();

    // ---- a 16-bit unsigned target with texels the game never wrote, as Unreal Engine 4 stores it and as 5 does
    for (const bool five : {false, true})
    {
        compose::ResetHistory();
        const char* const wantedName = five ? "unreal5/ndc/x-/y+" : "unreal/ndc/x-/y+";
        live::SceneCapture unreal = scene;
        unreal.velocity = (five ? game.unreal5Velocity : game.unrealVelocity).texture.Get();
        unreal.velocityFormat = DXGI_FORMAT_R16G16_UNORM;
        live_policy::Hypothesis unorms[live_policy::kMaxHypotheses]{};
        const uint32_t unormCount = live_policy::BuildHypotheses(DXGI_FORMAT_R16G16_UNORM, unorms);
        if (unormCount != 32) return Fail("thirty-two hypotheses for an unsigned target");
        audit.Start(unormCount);
        // A stored x of zero is "no data" whatever y holds once a hypothesis of the set has the marker rule: the whole
        // left quarter, under a point and in its mirrored row alike, is left out.
        if (!Learn(game, unreal, unorms, unormCount, 20, kSamples / 4, audit, pairs, provenAfter)) return Fail("learning from the unsigned target");
        live_policy::DescribeHypothesis(unorms[audit.Best()], best, sizeof(best));
        std::printf("unsigned target, Unreal Engine %d: %u pairs, proven after %u, best %s at %.3f of \"nothing moved\"\n",
            five ? 5 : 4, pairs, provenAfter, best, audit.BestRatio());
        if (audit.State() != live_policy::AuditState::eProven) return Fail("the unsigned target's decoding was not proven");
        if (std::strcmp(best, wantedName)) return Fail("the unsigned target: the wrong decoding was proven");
        if (provenAfter != live_policy::kMinAuditPairs) return Fail("the unsigned target: proof took more pairs than the policy asks for");
        if (!(audit.BestRatio() < 0.5)) return Fail("the unsigned target: the right decoding costs too much");

        // Each target reads as the other engine's nowhere near the picture's move.
        const int otherIndex = Find(unorms, unormCount, five ? "unreal/ndc/x-/y+" : "unreal5/ndc/x-/y+");
        const int index = Find(unorms, unormCount, wantedName);
        if (index < 0 || otherIndex < 0) return Fail("the hypotheses for an unsigned target have other names");
        if (!(audit.Ratio(uint32_t(otherIndex)) > 1.3 * audit.BestRatio())) return Fail("the unsigned target: the other engine's decoding fits as well");
        {
            compose::Inputs inputs = game.InputsFor(&unreal);
            inputs.motion = live_policy::MotionSource::eVelocity;
            inputs.decode = live_policy::DecodeOf(unorms[index], kWidth, kHeight);
            const UnrealExpected expected{inputs.decode, five};
            float wantedX = 0.0f, wantedY = 0.0f;
            expected(kWidth - 1, kHeight - 1, wantedX, wantedY);
            if (!(std::fabs(wantedX - kVectorX) <= 0.05f) || !(std::fabs(wantedY - kVectorY) <= 0.05f))
                return Fail("the test's own encoding does not come to the picture's move");
            if (!game.Present(inputs, feed) || !feed.sceneMotion
                || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, five ? "motion decoded as unreal5/ndc" : "motion decoded as unreal/ndc",
                    expected))
                return Fail("motion from the unsigned target");
        }
    }

    // ---- the camera-motion fill: where the game wrote no vector, the camera's own motion fitted to the ones it did
    // write; a held fit stands in where too few are written; the picture vetoes a small or held motion it disagrees
    // with; never on what is nearer than every point the fit kept
    live::SceneCapture filling = scene;
    filling.depth = game.fillDepth.texture.Get();
    filling.velocity = game.fillVelocity.texture.Get();
    filling.reversedKnown = filling.reversed = true;
    compose::Inputs filled = decoded;
    filled.scene = &filling;
    filled.fill = true;
    compose::FillReport report{};
    if (compose::CollectFill(report) || report.frames) return Fail("fill counts before any frame asked for the fill");
    // The first frame has no picture of the frame before, and needs none: a large fresh fit stands.
    if (!game.Present(filled, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the fill's first frame", FillExpected{true}))
        return Fail("the fill's first frame");
    // No fit has come back yet, and the fill did not run the frame before: the generator is told nothing of the camera.
    if (feed.cameraKnown) return Fail("the generator's camera on the fill's first frame");
    uint32_t reported = compose::CollectFill(report);
    ShowFill("fill, first frame", report);
    if (reported != 1 || report.fitted != 1 || report.held || report.judged || report.used != 1 || report.filled != kFillFilledTexels
        || report.empty != kFillEmptyTexels || report.texels != uint64_t(kWidth) * kHeight)
        return Fail("the fill's first frame: its counts");
    report = compose::FillReport{};
    // A fitted motion: a tenth of a pixel (the solve in float32 comes to about 0.03 here).
    if (!game.Present(filled, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the fill", FillExpected{true}))
        return Fail("the distant ground filled with the camera's motion, the cockpit left at zero");
    // The first frame's fit came back after it: the generator's camera for this frame, one frame old.
    if (!feed.cameraKnown || feed.cameraAge != 1 || !CameraMoves(feed))
        return Fail("the generator's camera from the fit that came back");
    reported = compose::CollectFill(report);
    ShowFill("fill", report);
    if (reported != 1 || report.fitted != 1 || report.judged != 1 || report.used != 1 || report.empty != kFillEmptyTexels
        || report.filled != kFillFilledTexels || !(report.miss < 0.05) || !(report.moved * 4 < report.still)
        || !(report.nearest > 0.0199f && report.nearest < 0.02065f))
        return Fail("the fill: its counts");
    // Vectors in one corner only, too few and too close together to tell the camera's motion by (the game's vectors
    // hidden behind the player's hands): the last fit stands in, with its nearest point, for 4 frames in a row.
    live::SceneCapture cornered = filling;
    cornered.velocity = game.cornerVelocity.texture.Get();
    compose::Inputs corner = filled;
    corner.scene = &cornered;
    report = compose::FillReport{};
    for (int index = 0; index < 4; ++index)
    {
        if (!game.Present(corner, feed)) return Fail("a held fit's frame");
        if ((index == 0 || index == 3) && !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "a held fit", FillExpected{true}))
            return Fail("the last fit standing in for a frame without enough vectors");
        compose::CollectFill(report);
    }
    ShowFill("fill, held", report);
    if (report.frames != 4 || report.fitted || report.held != 4 || report.judged != 4 || report.used != 4)
        return Fail("a held fit: its counts");
    // The 5th such frame in a row: no longer.
    report = compose::FillReport{};
    if (!game.Present(corner, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "a held fit, too long", CornerExpected{}))
        return Fail("a held fit after 4 frames");
    compose::CollectFill(report);
    ShowFill("fill, held too long", report);
    if (report.frames != 1 || report.fitted || report.held || report.used || report.filled) return Fail("a held fit after 4 frames: its counts");
    // Switched off: the ground stays as the game left it, and nothing is counted.
    compose::Inputs unfilled = filled;
    unfilled.fill = false;
    report = compose::FillReport{};
    if (!game.Present(unfilled, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "the fill switched off", FillExpected{false})
        || compose::CollectFill(report) || report.frames || feed.cameraKnown)
        return Fail("the fill switched off");
    // A small motion in the game's vectors while the picture stands still (a camera at rest beside swaying plants):
    // the fit holds, the picture does not agree with it, and nothing is filled. Its first frame, with no picture of
    // the frame before, is not filled either.
    game.picture = Picture::eStill;
    live::SceneCapture smaller = filling;
    smaller.velocity = game.smallVelocity.texture.Get();
    compose::Inputs slight = filled;   // not "small": a Windows SDK macro (rpcndr.h)
    slight.scene = &smaller;
    report = compose::FillReport{};
    for (int index = 0; index < 2; ++index)
    {
        if (!game.Present(slight, feed)
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "a small motion beside a still picture", SmallExpected{}))
            return Fail("a small motion beside a still picture");
        compose::CollectFill(report);
    }
    ShowFill("fill, small motion and still picture", report);
    if (report.frames != 2 || report.fitted != 2 || report.judged != 1 || report.used || report.filled)
        return Fail("a small motion beside a still picture: its counts");
    // A light the camera carries (the seaglide's lamps in Subnautica, 14 Nov): the lower half of the picture stands
    // still on the screen while the game's vectors, and the fit, say everything moved. With the light check the
    // distant ground keeps its zero where the picture of the frame before matches better unmoved; its moving upper
    // part is filled as before. The first frame of this picture is judged against the still one before it, and only
    // makes the history.
    game.picture = Picture::eLowerStill;
    compose::Inputs lit = filled;
    lit.light = true;
    if (!game.Present(lit, feed)) return Fail("a carried light's first frame");
    compose::CollectFill(report);
    report = compose::FillReport{};
    uint64_t standing = 0, keptStill = 0;
    if (!game.Present(lit, feed) || !CarriedIs(gpu, feed, standing, keptStill)) return Fail("a carried light");
    compose::CollectFill(report);
    ShowFill("fill, carried light", report);
    std::printf("fill, carried light: the standing part's texels %llu, left at zero %llu\n",
        static_cast<unsigned long long>(standing), static_cast<unsigned long long>(keptStill));
    if (report.frames != 1 || report.fitted != 1 || report.judged != 1 || report.used != 1 || !report.carried
        || report.filled + report.carried != kFillFilledTexels || !standing || keptStill * 10 < standing * 9)
        return Fail("a carried light: its counts");
    // The check switched off: the same picture is filled everywhere, and nothing is carried.
    compose::Inputs unlit = filled;
    report = compose::FillReport{};
    if (!game.Present(unlit, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "a carried light, check off", FillExpected{true}))
        return Fail("a carried light with the check switched off");
    compose::CollectFill(report);
    if (report.frames != 1 || report.carried || report.filled != kFillFilledTexels)
        return Fail("a carried light with the check switched off: its counts");
    // A plain wall in a fast turn, its soft shading standing still on the screen: nothing on it stood still to see, so
    // the check leaves the fill alone. The first frame only makes the history.
    game.picture = Picture::ePlainWall;
    live::SceneCapture turnScene = filling;
    turnScene.velocity = game.turnVelocity.texture.Get();
    compose::Inputs walled = lit;
    walled.scene = &turnScene;
    if (!game.Present(walled, feed)) return Fail("a plain wall's first frame");
    compose::CollectFill(report);
    report = compose::FillReport{};
    uint64_t wall = 0;
    const bool wallMoves = game.Present(walled, feed) && WallIs(gpu, feed, wall);
    compose::CollectFill(report);
    ShowFill("fill, plain wall", report);
    if (!wallMoves) return Fail("a plain wall kept still inside a turning scene");
    if (report.frames != 1 || report.fitted != 1 || report.judged != 1 || report.used != 1 || !wall
        || report.filled + report.carried != kFillFilledTexels || report.carried > uint64_t(2 * kWallBand) * kWidth)
        return Fail("a plain wall: its counts");

    // motionkeep.3: the audit of the same turn. The wall has nothing to see, so its points are left out: about half the
    // grid is compared, and there the right reading explains the picture.
    compose::Inputs wallAudit = walled;
    wallAudit.audit = true;
    wallAudit.hypotheses = floats;
    wallAudit.hypothesisCount = floatCount;
    live::SceneCapture turnedWhole = turnScene;
    turnedWhole.velocity = game.turnWhole.texture.Get();
    wallAudit.scene = &turnedWhole;
    compose::Collect(spare, 8);
    if (!game.Present(wallAudit, feed) || !game.Present(wallAudit, feed)) return Fail("the audit beside a plain wall: frames");
    compose::CollectFill(report);
    live_policy::AuditPair wallPair{};
    for (uint32_t back = compose::Collect(spare, 8); back; --back)
        if (spare[back - 1].compared) { wallPair = spare[back - 1]; break; }
    uint64_t bestWarped = UINT64_MAX;
    for (uint32_t index = 0; index < floatCount; ++index) bestWarped = (std::min)(bestWarped, wallPair.warped[index]);
    std::printf("audit beside a plain wall: %u of %u points, best reading %llu against nothing moved %llu\n", wallPair.samples,
        kSamples, static_cast<unsigned long long>(bestWarped), static_cast<unsigned long long>(wallPair.still));
    if (wallPair.samples * 10 < kSamples * 4 || wallPair.samples * 10 > kSamples * 6 || bestWarped * 2 > wallPair.still)
        return Fail("the audit let a plain wall speak");
    // motionkeep.3: from the game's vectors to the picture camera in the middle of a turn of 120 pixels a frame, nearly
    // four times what FlowCS reaches from a standstill here: the first frame of the picture camera has the motion already,
    // found around the last camera's, and so have those after it.
    compose::Inputs beforeHandover = walled;
    beforeHandover.fillPicture = true;
    if (!game.Present(beforeHandover, feed) || !game.Present(beforeHandover, feed)) return Fail("before the handover");
    compose::CollectFill(report);
    compose::Inputs handed = beforeHandover;
    handed.motion = live_policy::MotionSource::ePicture;
    report = compose::FillReport{};
    for (int index = 0; index < 6; ++index)
    {
        if (!game.Present(handed, feed) || !feed.pictureMotion || !WallIs(gpu, feed, wall))
        {
            std::printf("handover: frame %d\n", index);
            return Fail("the picture camera taking over in a fast turn");
        }
        compose::CollectFill(report);
    }
    ShowFill("picture camera, taking over in a fast turn", report);
    if (report.frames != 6 || report.picture != 6 || report.fitted != 6 || report.held || report.used != 6)
        return Fail("the picture camera taking over in a fast turn: its counts");

    // motionkeep.1: a game that wrote vectors in one corner only, for more frames than a held fit lasts (Mirror's Edge
    // Catalyst, 22 Dec: a frame of zeros each time). With fillPicture the fit reads how the picture moved where the game
    // wrote nothing: every frame has a fit of its own, and every texel the camera's motion.
    game.picture = Picture::eMoving;
    compose::Inputs scarce = corner;
    scarce.fillPicture = true;
    if (!game.Present(scarce, feed) || !game.Present(scarce, feed)) return Fail("few vectors beside the picture: first frames");
    compose::CollectFill(report);
    report = compose::FillReport{};
    for (int index = 0; index < 7; ++index)
    {
        if (!game.Present(scarce, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "few vectors beside the picture", EveryExpected{}))
            return Fail("few vectors beside the picture: the camera's motion everywhere");
        compose::CollectFill(report);
    }
    ShowFill("fill, few vectors beside the picture", report);
    if (report.frames != 7 || report.fitted != 7 || report.held || report.used != 7 || report.picture
        || report.filled != 7 * (uint64_t(kWidth) * kHeight - uint64_t(kCornerSide) * kCornerSide))
        return Fail("few vectors beside the picture: its counts");

    // worldNear: in a game whose own camera is known, what it left empty is the world however near: the cockpit is
    // filled as well, on a fit's frame and on a held one's. It lies 25 times nearer than anything the fit was made from
    // (nearness 0.5 against 0.02), and still moves as the picture does: the fit is not stretched out to it (motionkeep.1
    // moved it 6.74, 4.55 pixels instead of 6, 4).
    compose::Inputs known = filled;
    known.worldNear = true;
    if (!game.Present(known, feed)) return Fail("near places in a game whose camera is known: first frame");
    compose::CollectFill(report);
    report = compose::FillReport{};
    if (!game.Present(known, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "near places filled", EveryExpected{}))
        return Fail("near places in a game whose camera is known");
    compose::CollectFill(report);
    ShowFill("fill, near places", report);
    if (report.frames != 1 || report.fitted != 1 || report.used != 1 || report.filled != kFillEmptyTexels)
        return Fail("near places in a game whose camera is known: its counts");
    compose::Inputs knownHeld = corner;
    knownHeld.worldNear = true;
    report = compose::FillReport{};
    if (!game.Present(knownHeld, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "near places on a held fit", EveryExpected{}))
        return Fail("near places on a held fit");
    compose::CollectFill(report);
    if (report.frames != 1 || report.fitted || report.held != 1) return Fail("near places on a held fit: its counts");
    // Without either the cockpit keeps its zero, as before.
    report = compose::FillReport{};
    if (!game.Present(filled, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "near places left alone", FillExpected{true}))
        return Fail("near places in a game whose camera is not known");
    compose::CollectFill(report);

    // ---- where the game's vector disagrees with the camera's motion (CameraMotion): the patch with half the move and
    // the figure standing still. "game" keeps both and counts nothing; "all" gives both the camera's motion; "judged"
    // gives it to the patch, whose picture moved with the camera, wherever the picture can tell, and leaves the figure
    // its own. The first frame of this picture only makes the history the judged one is compared with.
    game.picture = Picture::eFigureStill;
    live::SceneCapture misfit = filling;
    misfit.velocity = game.misfitVelocity.texture.Get();
    compose::Inputs ownVectors = filled;
    ownVectors.scene = &misfit;
    compose::Inputs allCamera = ownVectors;
    allCamera.cameraMotion = live_policy::CameraMotion::eAll;
    compose::Inputs judgedCamera = ownVectors;
    judgedCamera.cameraMotion = live_policy::CameraMotion::eJudged;
    uint64_t replacedPatch = 0;
    if (!game.Present(ownVectors, feed)) return Fail("the disagreeing scene's first frame");
    compose::CollectFill(report);
    report = compose::FillReport{};
    if (!game.Present(ownVectors, feed) || !MisfitIs(gpu, feed, live_policy::CameraMotion::eGame, replacedPatch))
        return Fail("CameraMotion=game: the game's vectors stand");
    compose::CollectFill(report);
    ShowFill("camera motion, game", report);
    if (report.frames != 1 || report.fitted != 1 || report.used != 1 || report.off || report.replaced)
        return Fail("CameraMotion=game: its counts");
    report = compose::FillReport{};
    if (!game.Present(allCamera, feed) || !MisfitIs(gpu, feed, live_policy::CameraMotion::eAll, replacedPatch))
        return Fail("CameraMotion=all: the camera's motion everywhere");
    compose::CollectFill(report);
    ShowFill("camera motion, all", report);
    if (report.frames != 1 || report.fitted != 1 || report.used != 1 || report.off != kPatchTexels + kFigureTexels
        || report.replaced != report.off)
        return Fail("CameraMotion=all: its counts");
    report = compose::FillReport{};
    if (!game.Present(judgedCamera, feed) || !MisfitIs(gpu, feed, live_policy::CameraMotion::eJudged, replacedPatch))
        return Fail("CameraMotion=judged: the camera's motion where the picture bears it out");
    compose::CollectFill(report);
    ShowFill("camera motion, judged", report);
    std::printf("camera motion, judged: the patch's texels %llu, given the camera's motion %llu\n",
        static_cast<unsigned long long>(kPatchTexels), static_cast<unsigned long long>(replacedPatch));
    if (report.frames != 1 || report.fitted != 1 || report.judged != 1 || report.used != 1
        || report.off != kPatchTexels + kFigureTexels || report.replaced < replacedPatch || replacedPatch * 10 < kPatchTexels * 8
        || report.replaced - replacedPatch > kFigureTexels / 4)
        return Fail("CameraMotion=judged: its counts");
    // Without the fill the switch does nothing.
    compose::Inputs judgedUnfilled = judgedCamera;
    judgedUnfilled.fill = false;
    report = compose::FillReport{};
    if (!game.Present(judgedUnfilled, feed) || !MisfitIs(gpu, feed, live_policy::CameraMotion::eGame, replacedPatch)
        || compose::CollectFill(report) || report.frames)
        return Fail("CameraMotion=judged without the fill");
    game.picture = Picture::eMoving;

    // ---- the game's own camera (ue4view.1): its ClipToPrevClip, read from its view buffer, stands in for the fit. On
    // the fill's scene it fills the distant ground and the cockpit too (an engine that hands over its camera writes
    // vectors for whatever moves with it), from its first frame on, whatever the picture says; the generator gets it
    // for this very frame. Without the fill the game's zeros stay, and the generator still gets it. Switched off, the
    // fit as before.
    {
        live::SceneCapture gameScene = filling;
        gameScene.gameCameraKnown = true;
        // The picture's move as a camera: x' = x + 2 kVectorX / width, y' = y - 2 kVectorY / height.
        const float gameCamera[11] = {1.0f, 0.0f, 0.0f, 2.0f * kVectorX / float(kWidth), 0.0f, 1.0f, 0.0f,
            -2.0f * kVectorY / float(kHeight), 0.0f, 0.0f, 0.0f};
        std::memcpy(gameScene.gameCamera, gameCamera, sizeof(gameCamera));
        compose::Inputs gameInputs = filled;
        gameInputs.scene = &gameScene;
        gameInputs.gameCamera = true;
        compose::CollectFill(report);
        for (int index = 0; index < 2; ++index)
        {
            report = compose::FillReport{};
            if (!game.Present(gameInputs, feed)
                || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "the game's camera", Everywhere{kVectorX, kVectorY}))
                return Fail("the game's camera: the distant ground and the cockpit filled with its motion");
            if (!feed.cameraKnown || feed.cameraAge != 0 || std::memcmp(feed.camera, gameCamera, sizeof(gameCamera)) != 0
                || !CameraMoves(feed))
                return Fail("the game's camera: the generator's camera, this very frame's");
            compose::CollectFill(report);
            ShowFill(index ? "game camera" : "game camera, first frame", report);
            if (report.frames != 1 || report.game != 1 || report.fitted || report.held || report.used != 1
                || report.empty != kFillEmptyTexels || report.filled != kFillEmptyTexels)
                return Fail("the game's camera: its counts");
            // The second frame is judged against a picture of the same motion: the camera bears it out.
            if (index == 1 && (report.judged != 1 || !(report.moved * 4 < report.still)))
                return Fail("the game's camera: judged against the picture");
        }
        compose::Inputs gameUnfilled = gameInputs;
        gameUnfilled.fill = false;
        report = compose::FillReport{};
        if (!game.Present(gameUnfilled, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "the game's camera, no fill",
                FillExpected{false}))
            return Fail("the game's camera without the fill: the game's zeros stay");
        if (!feed.cameraKnown || feed.cameraAge != 0 || compose::CollectFill(report) || report.frames)
            return Fail("the game's camera without the fill: the generator still gets it, and nothing is counted");
        compose::Inputs gameOff = gameInputs;
        gameOff.gameCamera = false;
        report = compose::FillReport{};
        if (!game.Present(gameOff, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the game's camera switched off",
                FillExpected{true}))
            return Fail("the game's camera switched off: the fit as before");
        compose::CollectFill(report);
        ShowFill("game camera switched off", report);
        if (report.frames != 1 || report.game || report.fitted != 1 || report.filled != kFillFilledTexels)
            return Fail("the game's camera switched off: its counts");
    }

    // ---- the picture camera (floor.1): no vectors of the game's, and the camera's motion all the same, measured from
    // how the picture moved since the frame before. With nothing captured at all; with the scene's depth; beside a
    // velocity texture that is still being audited; and around a figure that stands still on the screen
    {
        game.picture = Picture::eMoving;
        report = compose::FillReport{};
        compose::CollectFill(report);   // whatever the frames before left on its way
        report = compose::FillReport{};
        compose::Inputs pictured = game.InputsFor(nullptr);
        pictured.motion = live_policy::MotionSource::ePicture;
        // Its first frame only stores the picture: a flat far plane, zero vectors, nothing counted.
        if (!game.Present(pictured, feed) || feed.sceneDepth || feed.sceneMotion || feed.pictureMotion || feed.cameraKnown
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "the picture camera's first frame: depth", Flat{1.0f})
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.0f, "the picture camera's first frame", unmoved)
            || compose::CollectFill(report) || report.frames)
            return Fail("the picture camera's first frame only stores the picture");
        // The second: the picture's move on every texel, to a tenth of a pixel, over the same flat far plane.
        if (!game.Present(pictured, feed) || feed.sceneDepth || feed.sceneMotion || !feed.pictureMotion
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "the picture camera: depth", Flat{1.0f})
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the picture camera", moved))
            return Fail("the picture camera: the picture's move on every texel");
        // No fit has come back yet, and none was made the frame before.
        if (feed.cameraKnown) return Fail("the generator's camera before a fit of the picture camera came back");
        uint32_t counted = compose::CollectFill(report);
        ShowFill("picture camera", report);
        const uint64_t every = uint64_t(kWidth) * kHeight;
        if (counted != 1 || report.picture != 1 || report.fitted != 1 || report.held || report.game || report.judged != 1
            || report.used != 1 || report.texels != every || report.empty != every || report.filled != every || report.carried
            || report.points < 1200 || report.kept < 1200 || !(report.miss < 0.05) || !(report.moved * 4 < report.still))
            return Fail("the picture camera: its counts");
        // The third: the fit that came back is the generator's camera, one frame old.
        report = compose::FillReport{};
        if (!game.Present(pictured, feed) || !feed.pictureMotion
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the picture camera, third frame", moved))
            return Fail("the picture camera's third frame");
        if (!feed.cameraKnown || feed.cameraAge != 1 || !CameraMoves(feed))
            return Fail("the generator's camera from the picture camera's fit");
        // An ordinary audit interval keeps the camera. A discontinuity drops both a known
        // fit and the newer result that is waiting for collection, even at an identical size.
        compose::ResetHistory(false);
        if (!game.Present(pictured, feed) || !feed.pictureMotion || !feed.cameraKnown)
            return Fail("an audit-only reset discarded a continuous camera");
        compose::ResetHistory();
        report = compose::FillReport{};
        if (compose::CollectFill(report) || report.frames)
            return Fail("a pending fit crossed a camera reset");
        pictured.cameraFitFrames = 12;
        if (!game.Present(pictured, feed) || feed.pictureMotion || feed.cameraKnown
            || !game.Present(pictured, feed) || !feed.pictureMotion || feed.cameraKnown)
            return Fail("a previous camera or image survived a scene reset");
        pictured.cameraFitFrames = 0;
        compose::CollectFill(report);

        // A picture that stands still: nothing moves. (Its first frame is measured against the last moving one, many
        // frames' moves away, and is not looked at.)
        game.picture = Picture::eStill;
        if (!game.Present(pictured, feed)) return Fail("a still picture's first frame under the picture camera");
        if (!game.Present(pictured, feed) || !feed.pictureMotion
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "the picture camera on a still picture", unmoved))
            return Fail("the picture camera on a picture that stands still");
        compose::CollectFill(report);

        // After 2.1.0: a still scene of fine texture, drawn at another part of a pixel every frame as while DLSS runs. The
        // camera did not move, and what is left of the measuring has to stay too small for DLSS to smear the texture.
        game.picture = Picture::eJittered;
        compose::Inputs jittered = pictured;
        for (int index = 0; index < 10; ++index)
        {
            float beforeX = 0.0f, beforeY = 0.0f, nowX = 0.0f, nowY = 0.0f;
            JitterAt(game.frame - 1, beforeX, beforeY);
            JitterAt(game.frame, nowX, nowY);
            jittered.jitterStepX = beforeX - nowX;
            jittered.jitterStepY = beforeY - nowY;
            if (!game.Present(jittered, feed)) return Fail("a jittered still picture's frame");
            if (index >= 2 && (!feed.pictureMotion
                || !MotionIs(gpu, feed, kWidth, kHeight, 0.3f, "the picture camera on a jittered still picture", unmoved)))
                return Fail("the picture camera took the jitter for a camera that moves");
            if (index == 1) {
                compose::CollectFill(report);
                report = compose::FillReport{};
            }
        }
        compose::CollectFill(report);
        ShowFill("picture camera, jittered still picture", report);
        // Each place's own error: 0.24 of a pixel before it was refined, 0.05 after.
        if (report.fitted < 4 || !(report.miss < 0.1 * report.fitted)) return Fail("the picture camera on a jittered still picture: its places");

        // With the scene's depth, of known direction, and still no vectors: the fit reads the depth, the output keeps
        // it, and the motion is the picture's. The cockpit moves with the picture here, and is filled like the rest.
        game.picture = Picture::eMoving;
        live::SceneCapture deep{};
        deep.depth = game.fillDepth.texture.Get();
        deep.depthRead = DXGI_FORMAT_R32_FLOAT;
        deep.depthWidth = kWidth;
        deep.depthHeight = kHeight;
        deep.depthFresh = true;
        deep.reversedKnown = deep.reversed = true;
        compose::Inputs picturedDeep = game.InputsFor(&deep);
        picturedDeep.motion = live_policy::MotionSource::ePicture;
        if (!game.Present(picturedDeep, feed)) return Fail("the picture camera with depth: the frame after the still ones");
        compose::CollectFill(report);
        report = compose::FillReport{};
        if (!game.Present(picturedDeep, feed) || !feed.sceneDepth || feed.sceneMotion || !feed.pictureMotion
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "the picture camera with depth: depth", FillDepth)
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the picture camera with depth", moved))
            return Fail("the picture camera with the scene's depth");
        counted = compose::CollectFill(report);
        ShowFill("picture camera, with depth", report);
        // The nearest place its fit kept is on the cockpit (depth 0.5, reversed): nothing is nearer, so nothing is held back.
        if (counted != 1 || report.picture != 1 || report.fitted != 1 || report.used != 1 || report.filled != every
            || !(report.miss < 0.05) || !(report.nearest > 0.49f && report.nearest < 0.51f))
            return Fail("the picture camera with the scene's depth: its counts");

        // depthmiss.1: one frame the depth is missing from. It stores its picture and solves nothing, and the frame after it
        // goes on from there with the fit from before the gap. A second one in a row has no fit any more.
        picturedDeep.cameraFitFrames = 12;
        if (!game.Present(picturedDeep, feed) || !feed.pictureMotion || !feed.pictureFit || !feed.cameraKnown)
            return Fail("the picture camera with depth: running before a missed frame");
        compose::CollectFill(report);
        compose::Inputs missing = game.InputsFor(nullptr);
        missing.motion = live_policy::MotionSource::ePicture;
        missing.cameraFitFrames = 12;
        missing.depthMissed = true;
        compose::ResetHistory(false);
        if (!game.Present(missing, feed) || feed.sceneDepth || feed.pictureMotion || feed.pictureFit || feed.cameraKnown
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.0f, "the frame the depth is missing from", unmoved))
            return Fail("a missed depth frame was solved or kept a camera");
        compose::ResetHistory(false);
        if (!game.Present(picturedDeep, feed) || !feed.sceneDepth || !feed.pictureMotion || !feed.pictureFit || !feed.cameraKnown
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "the frame after a missed one: depth", FillDepth)
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the frame after a missed one", moved))
            return Fail("the picture camera did not go on after one missed depth frame");
        compose::CollectFill(report);
        compose::ResetHistory(false);
        if (!game.Present(missing, feed) || feed.pictureMotion) return Fail("a missed depth frame before a second one");
        compose::ForgetCamera();
        missing.depthMissed = false;
        if (!game.Present(missing, feed) || !feed.pictureMotion || feed.cameraKnown || feed.pictureFit
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "a second frame without depth", moved))
            return Fail("a second missed depth frame kept the camera of the frames before");
        compose::CollectFill(report);
        picturedDeep.cameraFitFrames = 0;

        // Beside a velocity texture the audit is still learning from (the feed's state while a game's vectors are
        // unproven): the audit's sums come back as before, and the motion written is the picture camera's.
        compose::Inputs learning = game.InputsFor(&scene);
        learning.motion = live_policy::MotionSource::ePicture;
        learning.audit = true;
        learning.hypotheses = floats;
        learning.hypothesisCount = floatCount;
        if (!game.Present(learning, feed)) return Fail("the picture camera beside the audit: first frame");
        compose::Collect(spare, 8);
        if (!game.Present(learning, feed) || !feed.sceneDepth || feed.sceneMotion || !feed.pictureMotion
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "the picture camera beside the audit: depth", SceneDepth)
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the picture camera beside the audit", moved))
            return Fail("the picture camera beside a velocity texture under audit");
        if (compose::Collect(spare, 8) != 1 || !spare[0].compared) return Fail("the audit's sums beside the picture camera");
        compose::CollectFill(report);

        // A figure that stands still on the screen while the rest moves (a game's interface), with the light check: the
        // places on it do not move with the camera and drop out of the fit, its texels keep their zero where the
        // picture can tell, and everything else gets the camera's motion.
        game.picture = Picture::eFigureStill;
        compose::Inputs picturedFigure = pictured;
        picturedFigure.light = true;
        if (!game.Present(picturedFigure, feed)) return Fail("a standing figure's first frame");
        compose::CollectFill(report);
        report = compose::FillReport{};
        uint64_t inside = 0, stayed = 0;
        if (!game.Present(picturedFigure, feed) || !feed.pictureMotion || !StandingFigureIs(gpu, feed, inside, stayed))
            return Fail("the picture camera around a figure that stands still");
        counted = compose::CollectFill(report);
        ShowFill("picture camera, standing figure", report);
        std::printf("picture camera, standing figure: the figure's inner texels %llu, left at zero %llu\n",
            static_cast<unsigned long long>(inside), static_cast<unsigned long long>(stayed));
        if (counted != 1 || report.picture != 1 || report.fitted != 1 || report.used != 1 || !report.carried
            || report.filled + report.carried != every || !inside || stayed * 10 < inside * 8)
            return Fail("the picture camera around a standing figure: its counts");

        // The picture's layers (flat2d.1). A picture that moves as one is the camera's as before, and no layer is found.
        compose::Inputs layeredPicture = pictured;
        layeredPicture.light = true;
        layeredPicture.layers = true;
        game.picture = Picture::eMoving;
        if (!game.Present(layeredPicture, feed)) return Fail("the layers' first frame");
        compose::CollectFill(report);
        report = compose::FillReport{};
        if (!game.Present(layeredPicture, feed) || !feed.pictureMotion
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the layers of a picture that moves as one", moved))
            return Fail("a picture that moves as one with the layers asked for");
        counted = compose::CollectFill(report);
        ShowFill("layers, one motion", report);
        std::printf("layers, one motion: frames %u, found %llu, texels %llu\n", report.layered,
            static_cast<unsigned long long>(report.layers), static_cast<unsigned long long>(report.layerTexels));
        if (counted != 1 || report.layered != 1 || report.layers || report.layerTexels || report.filled != every)
            return Fail("a picture that moves as one: its counts");
        // Three bands at three speeds: each gets its own, where one camera could be right for one of them.
        game.picture = Picture::eBands;
        if (!game.Present(layeredPicture, feed)) return Fail("the bands' first frame");
        compose::CollectFill(report);
        report = compose::FillReport{};
        if (!game.Present(layeredPicture, feed) || !feed.pictureMotion || !BandsAre(gpu, feed))
            return Fail("the layers of a 2D game");
        counted = compose::CollectFill(report);
        ShowFill("layers, three bands", report);
        std::printf("layers, three bands: frames %u, found %llu, texels %llu\n", report.layered,
            static_cast<unsigned long long>(report.layers), static_cast<unsigned long long>(report.layerTexels));
        if (counted != 1 || report.layered != 1 || report.layers < 2 || report.layers > 6 || report.layerTexels * 10 < every * 6
            || report.layerTexels * 10 > every * 7)
            return Fail("the layers of a 2D game: their counts");
        // The blocks lie differently against the tiles on every frame (flat2d.2: a third of them gave the average of two
        // bands to a strip at the picture's side).
        for (int more = 0; more < 6; ++more)
            if (!game.Present(layeredPicture, feed) || !BandsAre(gpu, feed)) return Fail("the layers of a 2D game, a later frame");
        // The same game keeping a depth target bound that it never writes to: measured, found to hold one value, and with
        // that said (Inputs::depthEmpty) composed as if there were none.
        live::SceneCapture cleared = deep;
        cleared.depth = game.emptyDepth.texture.Get();
        cleared.depthRead = DXGI_FORMAT_R32_FLOAT;
        cleared.depthWidth = kWidth;
        cleared.depthHeight = kHeight;
        cleared.depthFresh = cleared.reversedKnown = cleared.reversed = true;
        cleared.depthKey = 0x2D;
        compose::Inputs hollow = layeredPicture;
        hollow.scene = &cleared;
        hollow.orient = true;
        hollow.depthEmpty = true;
        live_policy::AuditPair contents[8]{};
        compose::Collect(contents, 8);
        if (!game.Present(hollow, feed) || feed.sceneDepth || !feed.pictureMotion || !BandsAre(gpu, feed)
            || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "an empty depth target: depth", Flat{0.0f}))
            return Fail("a 2D game with a depth target it never writes to");
        if (compose::Collect(contents, 8) != 1 || contents[0].depthKey != 0x2D || contents[0].depthPoints != kSamples
            || contents[0].depthVaried)
            return Fail("an empty depth target's measurement");
        // A camera read at the draws into such a target is not the scene's (Vampire Survivors, 22 Dec: it stood still on
        // every frame, and the whole picture was told that nothing moved).
        cleared.gameCameraKnown = true;
        cleared.gameCamera[0] = cleared.gameCamera[5] = 1.0f;
        hollow.gameCamera = true;
        if (!game.Present(hollow, feed) || !feed.pictureMotion || !BandsAre(gpu, feed))
            return Fail("a still camera read at draws into an empty depth target");
        compose::Collect(contents, 8);
        compose::CollectFill(report);

        // What stays put on the screen, kept from frame to frame (staymask.1): a flat panel over the moving picture, with
        // the game's own camera and no vectors. Three frames one way, three back: every edge of the panel keeps its zero
        // on the last, though that frame's picture tells of two of them alone; the camera is judged without them; and
        // the world around gets the camera's motion. With the light check off nothing is held back.
        game.picture = Picture::ePanel;
        live::SceneCapture steered = deep;
        steered.gameCameraKnown = true;
        compose::Inputs picturedPanel = game.InputsFor(&steered);
        picturedPanel.motion = live_policy::MotionSource::ePicture;
        picturedPanel.gameCamera = true;
        picturedPanel.light = true;
        const auto steer = [&](bool back) {
            const float way = back ? 1.0f : -1.0f;   // the vectors run from this frame's place to the last one's
            const float steering[11] = {1.0f, 0.0f, 0.0f, way * 2.0f * float(game.moveX) / float(kWidth), 0.0f, 1.0f, 0.0f,
                way * -2.0f * float(game.moveY) / float(kHeight), 0.0f, 0.0f, 0.0f};
            std::memcpy(steered.gameCamera, steering, sizeof(steering));
            if (back) game.frame -= 2;   // Present paints this frame and counts on: the picture before the last one
            report = compose::FillReport{};
            return game.Present(picturedPanel, feed) && feed.pictureMotion;
        };
        compose::ResetHistory();   // the marks of the standing figure's frames go with it
        if (!steer(false)) return Fail("the panel's first frame");
        compose::CollectFill(report);
        if (report.judged || report.carried) return Fail("the panel's first frame has nothing to be judged against");
        uint64_t places = 0;
        for (int step = 0; step < 6; ++step)
        {
            if (!steer(step >= 3)) return Fail("the panel's frames");
            counted = compose::CollectFill(report);
            ShowFill("panel", report);
            if (counted != 1 || report.game != 1 || report.judged != 1 || report.filled + report.carried != every
                || report.stayed > report.carried)
                return Fail("the panel: its counts");
            if (!step) places = report.judgePoints;
        }
        uint64_t edge = 0, kept = 0;
        if (!PanelIs(gpu, feed, edge, kept)) return Fail("the panel: the world around it, or a vector that is neither");
        std::printf("panel: the texels of its left and lower edges %llu, left at zero %llu\n",
            static_cast<unsigned long long>(edge), static_cast<unsigned long long>(kept));
        if (!edge || kept * 100 < edge * 85) return Fail("the panel: the edges only earlier frames could tell");
        if (!report.stayed || report.judgePoints >= places || !(report.moved * 4 < report.still))
            return Fail("the panel: the camera is judged by what does not stay put");
        picturedPanel.light = false;
        if (!steer(true) || !MotionIs(gpu, feed, kWidth, kHeight, 0.1f, "the panel, light check off", Everywhere{-kVectorX, -kVectorY}))
            return Fail("the panel with the light check switched off");
        counted = compose::CollectFill(report);
        if (counted != 1 || report.carried || report.stayed || report.filled != every)
            return Fail("the panel with the light check switched off: its counts");

        // The same with the camera turning slowly, a pixel a frame, half a texel of the luma: text under it changed its
        // mind every frame as well (Krypta FM's subtitles). The left edge keeps its zero on the way back, and the marks
        // stay on the panel: the picture's own edges, resampled at half a texel, do not collect them.
        game.moveX = 1;
        game.moveY = 0;
        picturedPanel.light = true;
        compose::ResetHistory();
        if (!steer(false)) return Fail("the slow panel's first frame");
        compose::CollectFill(report);
        for (int step = 0; step < 6; ++step)
        {
            if (!steer(step >= 3)) return Fail("the slow panel's frames");
            counted = compose::CollectFill(report);
            ShowFill("slow panel", report);
            if (counted != 1 || report.game != 1 || report.judged != 1) return Fail("the slow panel: its counts");
        }
        if (!PanelEdge(gpu, feed, edge, kept)) return Fail("the slow panel: the motion could not be read back");
        std::printf("slow panel: the texels of its left edge %llu, left at zero %llu, marked in all %llu\n",
            static_cast<unsigned long long>(edge), static_cast<unsigned long long>(kept),
            static_cast<unsigned long long>(report.stayed));
        if (!edge || kept * 100 < edge * 85) return Fail("the slow panel: the edge only earlier frames could tell");
        constexpr uint64_t kPanelRing = uint64_t(kPanelRight - kPanelLeft + 8) * (kPanelBottom - kPanelTop + 8);
        if (!report.stayed || report.stayed > kPanelRing) return Fail("the slow panel: marks beyond the panel");
        game.moveX = kMoveX;
        game.moveY = kMoveY;

        // Asked for without an image: nothing to measure, zero vectors, and the frame is composed all the same.
        compose::Inputs blindPicture = pictured;
        blindPicture.color = nullptr;
        live::SceneCapture sized = deep;
        blindPicture.scene = &sized;
        report = compose::FillReport{};
        if (!game.Present(blindPicture, feed) || feed.pictureMotion || !feed.sceneDepth
            || !MotionIs(gpu, feed, kWidth, kHeight, 0.0f, "the picture camera without an image", unmoved)
            || compose::CollectFill(report) || report.frames)
            return Fail("the picture camera without an image");
        game.picture = Picture::eMoving;
    }

    // ---- refusals: nothing recorded, an empty frame, and no more than a line a second in the log
    const ULONGLONG burstStart = GetTickCount64();
    const int linesBefore = g_refusalLines;
    feed = dirty;
    if (compose::Record(nullptr, decoded, feed) || !Empty(feed)) return Fail("Record without a list");
    const auto refused = [&](const compose::Inputs& inputs) {
        live::FeedFrame out = dirty;
        if (!gpu.Begin()) return false;
        const bool recorded = compose::Record(gpu.list.Get(), inputs, out);
        return gpu.Finish(recorded) && !recorded && Empty(out);
    };
    live::SceneCapture wrong = scene;
    wrong.depthWidth = kWidth + 1;
    compose::Inputs wrongInputs = decoded;
    wrongInputs.scene = &wrong;
    if (!refused(wrongInputs)) return Fail("a depth capture of another size than it states");
    wrong = scene;
    wrong.depthRead = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    if (!refused(wrongInputs)) return Fail("a depth view its texture cannot take");
    wrong = scene;
    wrong.velocityFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!refused(wrongInputs)) return Fail("a velocity view in no velocity format");
    wrong = scene;
    wrong.velocityFormat = DXGI_FORMAT_R32G32_FLOAT;
    if (!refused(wrongInputs)) return Fail("a velocity view its texture cannot take");
    wrong = scene;
    wrong.depthLeft = UINT32_MAX;
    if (!refused(wrongInputs)) return Fail("depth origin overflow");
    wrong = scene;
    wrong.velocityTop = 1;
    if (!refused(wrongInputs)) return Fail("motion region outside allocation");
    wrong = scene;
    wrongInputs.colorWidth = kWidth;
    wrongInputs.colorHeight = kHeight;
    wrongInputs.colorLeft = 1;
    if (!refused(wrongInputs)) return Fail("colour region outside allocation");
    if (!refused(compose::Inputs{})) return Fail("nothing to take a size from");
    const ULONGLONG burstMs = GetTickCount64() - burstStart;
    if (ULONGLONG(g_refusalLines - linesBefore) > burstMs / 1000 + 1) return Fail("more than one refusal line a second");
    // And the next frame is composed as if nothing had happened.
    if (!game.Present(decoded, feed) || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "decoded motion after refusals", moved))
        return Fail("a frame after refusals");

    // ---- the end, and a second life
    compose::Destroy();
    if (compose::Created()) return Fail("Created() after Destroy");
    feed = dirty;
    if (compose::Record(gpu.list.Get(), decoded, feed) || !Empty(feed)) return Fail("Record after Destroy");
    if (compose::Collect(spare, 8)) return Fail("Collect after Destroy");
    if (!compose::Create(gpu.device.Get(), why) || !compose::Created()) return Fail("Create after Destroy");
    if (!game.Present(decoded, feed) || !feed.sceneDepth || !feed.sceneMotion
        || !DepthIs(gpu, feed, kWidth, kHeight, 0.0f, "scene depth after a second Create", SceneDepth)
        || !MotionIs(gpu, feed, kWidth, kHeight, 0.01f, "decoded motion after a second Create", moved))
        return Fail("a frame after a second Create");
    compose::Destroy();
    if (g_strayLines) return Fail("a log line without the module's prefix");
    return 0;
}

// With the debug layer on: only errors and worse are kept, so a few hundred frames of lesser messages cannot push
// one out of its store.
void KeepErrors(ID3D12Device* device)
{
    ComPtr<ID3D12InfoQueue> messages;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&messages))) || !messages) return;
    D3D12_MESSAGE_SEVERITY severities[] = {D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR};
    D3D12_INFO_QUEUE_FILTER filter{};
    filter.AllowList.NumSeverities = static_cast<UINT>(_countof(severities));
    filter.AllowList.pSeverityList = severities;
    messages->PushStorageFilter(&filter);
}

// What the debug layer stored as an error or worse. Printed, and counted.
int DebugErrors(ID3D12Device* device)
{
    ComPtr<ID3D12InfoQueue> messages;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&messages))) || !messages) return 0;
    int errors = 0;
    const UINT64 count = messages->GetNumStoredMessages();
    for (UINT64 index = 0; index < count; ++index)
    {
        SIZE_T bytes = 0;
        if (FAILED(messages->GetMessage(index, nullptr, &bytes)) || !bytes) continue;
        std::vector<uint8_t> storage(bytes);
        D3D12_MESSAGE* const message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (FAILED(messages->GetMessage(index, message, &bytes))) continue;
        if (message->Severity != D3D12_MESSAGE_SEVERITY_ERROR && message->Severity != D3D12_MESSAGE_SEVERITY_CORRUPTION) continue;
        if (errors++ < 12) std::printf("debug layer: %s\n", message->pDescription ? message->pDescription : "");
    }
    return errors;
}

bool ScreenLayers(Gpu& gpu)
{
    using scene_feed::layers::Detector;
    Detector probe;
    for (unsigned mode = 0; mode < 3; ++mode) {
        constexpr UINT w = 384, h = 216;
        Source world, final, replacement;
        const auto display = mode == 1 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        const auto flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (!MakeSource(gpu,w,h,display,flags,D3D12_RESOURCE_STATE_PRESENT,final)
            || !MakeSource(gpu,w,h,display,D3D12_RESOURCE_FLAG_NONE,mode == 1 ? D3D12_RESOURCE_STATE_COMMON : kRead,world)
            || !MakeSource(gpu,w,h,display,D3D12_RESOURCE_FLAG_NONE,kRead,replacement)) return false;
        const Detector::Pair pair{final.texture.Get(),world.texture.Get(),world.rest,mode != 2};
        const auto inside = [](UINT x,UINT y) { return x >= 297 && y >= 156; };
        for (uint32_t frame = 1; frame <= 8; ++frame) {
            const uint8_t scene = (frame & 1) ? 45 : 148;
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
                const bool hud = inside(x,y) || frame >= 7;
                for (UINT c = 0; c < 4; ++c) {
                    world.Row(y)[4*x+c] = c == 3 ? 255 : scene;
                    final.Row(y)[4*x+c] = c == 3 ? 255 : hud ? 230 : scene;
                    replacement.Row(y)[4*x+c] = c == 3 ? 255 : 80;
                }
            }
            if (!gpu.Begin()) return false;
            Upload(gpu.list.Get(),world);
            Upload(gpu.list.Get(),final);
            Upload(gpu.list.Get(),replacement);
            const UINT slot = (frame+mode) % 3;
            ID3D12Resource* kept = probe.Record(gpu.device.Get(),gpu.list.Get(),slot,frame,gpu.value,pair);
            const bool expected = frame >= 5 && frame <= 7;
            if (bool(kept) != expected) {
                std::printf("layer frame %u mode %u expected %d, %s\n",frame,mode,int(expected),probe.Reason());
                return false;
            }
            if (kept && frame == 6 && pair.restore) {
                // A stand-in for a successful terminal, same-size DLAA pass.
                const auto dest = Transition(kept,kRead,D3D12_RESOURCE_STATE_COPY_DEST);
                const auto src = Transition(replacement.texture.Get(),kRead,D3D12_RESOURCE_STATE_COPY_SOURCE);
                gpu.list->ResourceBarrier(1,&dest);
                gpu.list->ResourceBarrier(1,&src);
                gpu.list->CopyResource(kept,replacement.texture.Get());
                auto left = dest, right = src;
                std::swap(left.Transition.StateBefore,left.Transition.StateAfter);
                std::swap(right.Transition.StateBefore,right.Transition.StateAfter);
                gpu.list->ResourceBarrier(1,&left);
                gpu.list->ResourceBarrier(1,&right);
                probe.Restore(gpu.list.Get(),pair,kept);
            }
            if (!gpu.Finish(false)) return false;
            probe.Submitted(slot,gpu.value);
            if (!kept) continue;
            Texels before, after;
            if (!ReadBack(gpu,kept,before) || !ReadBack(gpu,final.texture.Get(),after,final.rest)) return false;
            const uint8_t shown = frame == 6 && pair.restore ? 80 : scene;
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
                const size_t at = size_t(4)*(y*w+x);
                if (before.bytes[at] != (frame == 7 ? 230 : shown)
                    || after.bytes[at] != (inside(x,y) || frame == 7 ? 230 : shown)) {
                    std::printf("screen mode %u frame %u pixel %u,%u got clean=%u final=%u\n",mode,frame,x,y,before.bytes[at],after.bytes[at]);
                    return false;
                }
            }
        }
        std::printf("screen layers mode %u: %u texels, late restore %d, fullscreen veto on the same frame\n",mode,w*h,int(pair.restore));
        probe.Reset();
    }
    probe.Release();
    return true;
}

// flat2d.1, Pair::standing: of what is drawn over the scene, the panel that stands still is the interface, and the
// character that walks past above it is not. Before the panel has stood for half a second everything stays in the picture.
bool StandingLayers(Gpu& gpu)
{
    using scene_feed::layers::Detector;
    Detector probe;
    for (unsigned mode = 0; mode < 2; ++mode) {
        constexpr UINT w = 384, h = 216;
        Source world, final;
        if (!MakeSource(gpu,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_PRESENT,final)
            || !MakeSource(gpu,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,D3D12_RESOURCE_FLAG_NONE,kRead,world)) return false;
        const Detector::Pair pair{final.texture.Get(),world.texture.Get(),world.rest,mode == 1,true};
        for (uint32_t frame = 1; frame <= 45; ++frame) {
            const uint8_t scene = (frame & 1) ? 45 : 148;
            const auto panel = [](UINT x,UINT y) { return x >= 297 && y >= 156; };
            const auto walker = [frame](UINT x,UINT y) { return x >= 2*frame && x < 2*frame+40 && y >= 40 && y < 80; };
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) for (UINT c = 0; c < 4; ++c) {
                world.Row(y)[4*x+c] = c == 3 ? 255 : scene;
                final.Row(y)[4*x+c] = c == 3 ? 255 : panel(x,y) ? 230 : walker(x,y) ? 200 : scene;
            }
            if (!gpu.Begin()) return false;
            Upload(gpu.list.Get(),world);
            Upload(gpu.list.Get(),final);
            const UINT slot = frame % 3;
            ID3D12Resource* kept = probe.Record(gpu.device.Get(),gpu.list.Get(),slot,frame,gpu.value,pair);
            if (kept && pair.restore) probe.Restore(gpu.list.Get(),pair,kept);
            if (!gpu.Finish(false)) return false;
            probe.Submitted(slot,gpu.value);
            if (frame != 20 && frame != 45) continue;
            Texels before, after;
            if (!kept || !ReadBack(gpu,kept,before) || !ReadBack(gpu,final.texture.Get(),after,final.rest)) return false;
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
                const size_t at = size_t(4)*(y*w+x);
                const uint8_t shown = panel(x,y) ? 230 : walker(x,y) ? 200 : scene;
                const uint8_t clean = panel(x,y) && frame == 45 ? scene : shown;
                if (before.bytes[at] != clean || after.bytes[at] != shown) {
                    std::printf("standing layers mode %u frame %u pixel %u,%u got clean=%u final=%u, expected %u and %u\n",
                        mode,frame,x,y,before.bytes[at],after.bytes[at],clean,shown);
                    return false;
                }
            }
        }
        std::printf("standing layers mode %u: the panel is kept apart, the walking character stays in the picture\n",mode);
        probe.Reset();
    }
    probe.Release();
    return true;
}

int Run()
{
    wchar_t setting[4]{};
    ComPtr<ID3D12Debug> debug;
    if (!GetEnvironmentVariableW(L"MFG_HARNESS_SCENEFEED_NO_DEBUG_LAYER", setting, _countof(setting))
        && SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug)
        debug->EnableDebugLayer();
    std::printf("debug layer: %s\n", debug ? "on" : "off");

    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return Skip("no DXGI factory");
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) return Skip("no WARP adapter");
    Game game;
    if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&game.gpu.device)))) return Skip("no D3D12 device on WARP");
    KeepErrors(game.gpu.device.Get());

    int result = 0;
    if (!game.gpu.CreateObjects()) result = Fail("queue, list and fence");
    else if (!game.Create()) result = Fail("the game's textures");
    else if (!ScreenLayers(game.gpu)) result = Fail("pre-interface comparison or recomposition");
    else if (!StandingLayers(game.gpu)) result = Fail("the interface told from characters by standing still");
    else result = Checks(game);
    compose::Destroy();
    // Listed whatever the checks said: an error here is often why one of them failed.
    const int errors = DebugErrors(game.gpu.device.Get());
    if (!result && errors) result = Fail("the composer's checks passed, but the debug layer reported errors (listed above)");
    if (!result && (!g_embedded || g_unexpectedModule)) result = Fail("expected embedded shaders and D3D12 alone");
    if (!result) std::printf("composer on WARP: passed (%d frames), embedded DXBC without runtime compiler\n", game.frame);
    if (game.gpu.done) CloseHandle(game.gpu.done);
    return result;
}
}

int main()
{
    return Run();
}
