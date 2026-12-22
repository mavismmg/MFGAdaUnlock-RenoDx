// SceneFeed live, the layer view (layerview.1, scene_feed/layer_view.h) on a real (WARP) device, so its shaders are
// compiled at run time and its pass actually runs. The "frame" is a picture of grey blocks whose top half moves right
// four pixels a frame and whose bottom half stands still (as a game's interface would); the generator's depth and
// motion vectors are half the frame's size, with regions of known values:
//   depth, by feed column: nearest (1 reversed), a hundredth of the way, the far plane (0 reversed), half way;
//   motion, current -> previous in feed texels: the top half (-2, 0), which is exactly how the picture moved; the
//   bottom left nothing; the bottom right (-2, 0) although that part stands still.
// Each view is read back and held against what the shader is meant to write there (the same formulas, on the CPU) and
// against what it means: near is red and far black, the vectors' colour is the way things move, the check is green
// where the vectors explain the picture, red where it stood still and they said it moved, grey where nothing changed
// and on a frame with no frame before it. Also: the frame from before the view comes back unchanged (DLSS-G's HUD-less
// image), the grid's quarters and its line, the opacity, FP16 (scRGB) and HDR10 (PQ) chains, a B8G8R8A8 chain, and a
// format the view refuses without recording anything.
// With the D3D12 debug layer installed, anything it calls an error fails the test (every barrier the view records is
// checked against the state the texture is in; MFG_HARNESS_SCENEFEED_NO_DEBUG_LAYER=1 runs without it).
// Exit code 77: no WARP device on this machine (not a failure of the view).
#include "scene_feed/layer_view.h"
#include "scene_feed/live_policy.h"
#include "single_module.h"
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace layer_view = scene_feed::layer_view;
namespace live_policy = scene_feed::live_policy;
using live_policy::LayerView;
using live_policy::ViewEncoding;

namespace
{
int g_strayLines = 0;
}

// The two functions of the module the view calls: its log, and its loader for System32 libraries.
namespace single_module
{
void Log(const wchar_t* text) noexcept
{
    static const wchar_t kPrefix[] = L"SCENEFEED_LIVE layer_view ";
    if (std::wcsncmp(text, kPrefix, _countof(kPrefix) - 1)) ++g_strayLines;
    std::printf("%ls\n", text);
}
HMODULE LoadSystemModule(const wchar_t* basename) noexcept
{
    return LoadLibraryExW(basename, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}
}

namespace
{
constexpr UINT kWidth = 160, kHeight = 120;           // the frame
constexpr UINT kFeedWidth = 80, kFeedHeight = 60;     // the generator's depth and motion vectors
constexpr int kBlock = 4;                             // the picture's blocks, frame pixels
constexpr int kMove = 4;                              // how far the top half moves right each frame, frame pixels
constexpr float kVectorX = -float(kMove) * float(kFeedWidth) / float(kWidth);   // feed texels, current -> previous
constexpr D3D12_RESOURCE_STATES kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static_assert(kVectorX == -2.0f);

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
    if (exponent <= 0) return uint16_t(sign);   // the values here are never that small
    if (exponent >= 31) return uint16_t(sign | 0x7C00u);
    uint32_t half = (uint32_t(exponent) << 10) | (mantissa >> 13);
    if (mantissa & 0x1000u) ++half;
    return uint16_t(sign | half);
}

float FromHalf(uint16_t half) noexcept
{
    const int exponent = (half >> 10) & 0x1F, mantissa = half & 0x3FF;
    float value = 0.0f;
    if (exponent == 0) value = std::ldexp(float(mantissa), -24);
    else if (exponent == 31) value = mantissa ? NAN : INFINITY;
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
    // Runs the list to its end.
    bool Finish()
    {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (FAILED(queue->Signal(fence.Get(), ++value))) return false;
        if (fence->GetCompletedValue() < value) {
            if (FAILED(fence->SetEventOnCompletion(value, done)) || WaitForSingleObject(done, 60000) != WAIT_OBJECT_0) return false;
        }
        return true;
    }
};

// A texture with the upload buffer that fills it. `rest`: the state it is left in between lists.
struct Texture
{
    ComPtr<ID3D12Resource> texture, upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint8_t* mapped = nullptr;
    UINT width = 0, height = 0, texelBytes = 0;
    D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COMMON;

    uint8_t* At(UINT x, UINT y) const noexcept
    {
        return mapped + size_t(footprint.Offset) + size_t(y) * footprint.Footprint.RowPitch + size_t(x) * texelBytes;
    }
};

bool MakeTexture(Gpu& gpu, UINT width, UINT height, DXGI_FORMAT format, UINT texelBytes, D3D12_RESOURCE_FLAGS flags,
    D3D12_RESOURCE_STATES rest, Texture& out)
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
    out = Texture{};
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
    out.texelBytes = texelBytes;
    out.rest = rest;
    return true;
}

// What the upload buffer holds, into the texture, which is left in its rest state.
void Upload(ID3D12GraphicsCommandList* list, const Texture& source)
{
    const D3D12_RESOURCE_BARRIER toCopy = Transition(source.texture.Get(), source.rest, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = source.texture.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = source.upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = source.footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    const D3D12_RESOURCE_BARRIER toRest = Transition(source.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, source.rest);
    list->ResourceBarrier(1, &toRest);
}

// A texture's texels, on a list of its own; it is taken from `state` and put back in it (the debug layer checks that
// it was in that state).
struct Texels
{
    std::vector<uint8_t> bytes;
    UINT width = 0, height = 0, texelBytes = 0;
    const uint8_t* At(UINT x, UINT y) const noexcept { return bytes.data() + (size_t(y) * width + x) * texelBytes; }
};

bool ReadBack(Gpu& gpu, ID3D12Resource* texture, D3D12_RESOURCE_STATES state, UINT texelBytes, Texels& out)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    ComPtr<ID3D12Resource> buffer;
    if (!total || rowBytes != desc.Width * texelBytes || rows != desc.Height
        || !MakeBuffer(gpu.device.Get(), total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, buffer) || !gpu.Begin())
        return false;
    const D3D12_RESOURCE_BARRIER toCopy = Transition(texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu.list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = buffer.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    const D3D12_RESOURCE_BARRIER back = Transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    gpu.list->ResourceBarrier(1, &back);
    if (!gpu.Finish()) return false;
    void* mapped = nullptr;
    const D3D12_RANGE whole{0, SIZE_T(total)};
    if (FAILED(buffer->Map(0, &whole, &mapped)) || !mapped) return false;
    out.bytes.resize(size_t(rowBytes) * rows);
    for (UINT row = 0; row < rows; ++row)
        std::memcpy(out.bytes.data() + size_t(rowBytes) * row,
            static_cast<const uint8_t*>(mapped) + size_t(footprint.Offset) + size_t(row) * footprint.Footprint.RowPitch, size_t(rowBytes));
    const D3D12_RANGE nothing{0, 0};
    buffer->Unmap(0, &nothing);
    out.width = UINT(desc.Width);
    out.height = desc.Height;
    out.texelBytes = texelBytes;
    return true;
}

// ---------------------------------------------------------------- the frame, the depth and the vectors
// The picture: grey blocks with a shade each, so a block and its neighbours never look alike in a row.
int Shade(int x, int y) noexcept
{
    const int bx = (x + 4000) / kBlock, by = (y + 4000) / kBlock;
    return 20 + ((bx * 3 + by * 5) % 7) * 36;
}
// Frame `frame`'s picture: the top half moved right by kMove a frame, the bottom half standing still.
int Picture(int x, int y, int frame) noexcept
{
    return y < int(kHeight / 2) ? Shade(x - kMove * frame, y) : Shade(x, y);
}

// Depth by feed column: reversed, so 1 is the nearest and 0 the far plane.
float Depth(UINT x) noexcept
{
    return x < 20 ? 1.0f : x < 40 ? 0.01f : x < 60 ? 0.0f : 0.5f;
}
void Motion(UINT x, UINT y, float& mx, float& my) noexcept
{
    mx = (y < kFeedHeight / 2 || x >= kFeedWidth / 2) ? kVectorX : 0.0f;
    my = 0.0f;
}

// ---------------------------------------------------------------- the shader's formulas on the CPU
struct Colour { double r = 0.0, g = 0.0, b = 0.0; };
Colour Lerp(const Colour& a, const Colour& b, double t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
double Saturate(double v) { return v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v; }

Colour Ramp(double x)
{
    static const Colour stops[7] = {{0.35, 0.10, 0.55}, {0.15, 0.30, 0.95}, {0.10, 0.75, 0.90}, {0.20, 0.80, 0.25},
        {0.95, 0.90, 0.15}, {1.00, 0.55, 0.05}, {0.95, 0.12, 0.08}};
    const double f = Saturate(x) * 6.0;
    const int i = f >= 5.0 ? 5 : int(f);
    return Lerp(stops[i], stops[i + 1], f - i);
}
// The depth view's colour of a reversed depth value.
Colour DepthColour(double stored)
{
    if (stored <= 0.0) return {};
    return Ramp(1.0 + std::log10(stored) * 0.25);
}
double SrgbToLinear(double c)
{
    c = Saturate(c);
    return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}
double Pq(double light)
{
    const double m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const double p = std::pow(light > 0.0 ? light : 0.0, m1);
    return std::pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}
Colour Encode(const Colour& c, ViewEncoding encoding)
{
    if (encoding == ViewEncoding::eScRgb) return {SrgbToLinear(c.r) * 2.0, SrgbToLinear(c.g) * 2.0, SrgbToLinear(c.b) * 2.0};
    if (encoding == ViewEncoding::eHdr10) {
        const double r = SrgbToLinear(c.r), g = SrgbToLinear(c.g), b = SrgbToLinear(c.b);
        return {Pq((0.6274 * r + 0.3293 * g + 0.0433 * b) * 0.016), Pq((0.0691 * r + 0.9195 * g + 0.0114 * b) * 0.016),
            Pq((0.0164 * r + 0.0880 * g + 0.8956 * b) * 0.016)};
    }
    return {Saturate(c.r), Saturate(c.g), Saturate(c.b)};
}
// The check view at frame pixel (x, y) of a full-screen view, the picture at `frame` against `frame` - 1 (grey shades,
// so luma is the shade).
Colour CheckColour(UINT x, UINT y, int frame, bool history)
{
    const double base = Picture(int(x), int(y), frame) / 255.0 * 0.35;
    const Colour grey{base, base, base};
    float mx = 0.0f, my = 0.0f;
    Motion(x * kFeedWidth / kWidth, y * kFeedHeight / kHeight, mx, my);
    const int backX = int(std::lround(mx * double(kWidth) / kFeedWidth)), backY = int(std::lround(my * double(kHeight) / kFeedHeight));
    if (!history || int(x) + backX < 0) return grey;
    double still = 0.0, moved = 0.0;
    for (int row = -1; row <= 1; ++row)
        for (int column = -1; column <= 1; ++column) {
            const int ax = int(x) + 2 * column, ay = int(y) + 2 * row;
            const double now = Picture(ax, ay, frame) / 255.0;
            still += std::fabs(now - Picture(ax, ay, frame - 1) / 255.0);
            moved += std::fabs(now - Picture(ax + backX, ay + backY, frame - 1) / 255.0);
        }
    still /= 9.0;
    moved /= 9.0;
    const double weight = Saturate(((still > moved ? still : moved) - 0.01) * 12.0);
    const double ratio = moved / (still > 0.0001 ? still : 0.0001);
    const Colour good{0.10, 0.90, 0.20}, middle{1.00, 0.85, 0.10}, bad{1.00, 0.15, 0.10};
    const Colour verdict = ratio < 0.5 ? good : ratio < 1.0 ? Lerp(good, middle, (ratio - 0.5) * 2.0) : Lerp(middle, bad, Saturate((ratio - 1.0) * 4.0));
    return Lerp(grey, verdict, weight);
}

// ---------------------------------------------------------------- the game
struct Game
{
    Gpu gpu;
    Texture frame;          // R8G8B8A8, rests in PRESENT as a swap chain's buffer does
    Texture depth, motion;  // rest in NON_PIXEL_SHADER_RESOURCE as the composer's outputs do
    uint32_t slot = 0;

    bool Create()
    {
        if (!MakeTexture(gpu, kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                D3D12_RESOURCE_STATE_PRESENT, frame)
            || !MakeTexture(gpu, kFeedWidth, kFeedHeight, DXGI_FORMAT_R32_FLOAT, 4, D3D12_RESOURCE_FLAG_NONE, kRest, depth)
            || !MakeTexture(gpu, kFeedWidth, kFeedHeight, DXGI_FORMAT_R16G16_FLOAT, 4, D3D12_RESOURCE_FLAG_NONE, kRest, motion))
            return false;
        for (UINT y = 0; y < kFeedHeight; ++y)
            for (UINT x = 0; x < kFeedWidth; ++x) {
                const float d = Depth(x);
                std::memcpy(depth.At(x, y), &d, 4);
                float mx = 0.0f, my = 0.0f;
                Motion(x, y, mx, my);
                const uint16_t halves[2] = {ToHalf(mx), ToHalf(my)};
                std::memcpy(motion.At(x, y), halves, 4);
            }
        return gpu.Begin() && (Upload(gpu.list.Get(), depth), Upload(gpu.list.Get(), motion), gpu.Finish());
    }
};

// Paints frame `number`'s picture into an 8-bit frame (alpha 200: the view must leave it).
void Paint8(const Texture& target, int number, bool bgra)
{
    for (UINT y = 0; y < target.height; ++y)
        for (UINT x = 0; x < target.width; ++x) {
            const uint8_t shade = uint8_t(Picture(int(x), int(y), number));
            uint8_t* const texel = target.At(x, y);
            texel[0] = texel[1] = texel[2] = shade;
            texel[3] = 200;
            (void)bgra;   // grey: the same bytes either way
        }
}

// One frame: the picture uploaded into `target`, the view recorded over it, the list run.
struct Drawn
{
    bool recorded = false;
    layer_view::Outcome outcome;
};
Drawn DrawFrame(Game& game, const Texture& target, int number, LayerView view, uint32_t opacity, ViewEncoding encoding,
    bool withDepth = true, bool sceneDepth = true, bool reversedKnown = true, bool reversed = true)
{
    Drawn drawn;
    if (!game.gpu.Begin()) return drawn;
    Upload(game.gpu.list.Get(), target);
    layer_view::Inputs in;
    in.view = view;
    in.opacityPercent = opacity;
    in.encoding = encoding;
    in.backBuffer = target.texture.Get();
    in.backBufferState = target.rest;
    in.depth = withDepth ? game.depth.texture.Get() : nullptr;
    in.motion = game.motion.texture.Get();
    in.feedWidth = kFeedWidth;
    in.feedHeight = kFeedHeight;
    in.sceneDepth = sceneDepth;
    in.reversedKnown = reversedKnown;
    in.reversed = reversed;
    in.slot = game.slot;
    in.frame = uint64_t(number);
    game.slot = (game.slot + 1) % layer_view::kSlots;
    drawn.recorded = layer_view::Record(game.gpu.device.Get(), game.gpu.list.Get(), in, drawn.outcome);
    if (!game.gpu.Finish()) drawn.recorded = false;
    return drawn;
}

// 8-bit texel against a colour (0..1) within `tolerance` of 255; a miss is printed unless `quiet`.
bool Near8(const uint8_t* texel, const Colour& expected, int tolerance, bool bgra = false, bool quiet = false)
{
    const int r = bgra ? texel[2] : texel[0], b = bgra ? texel[0] : texel[2];
    const int want[3] = {int(std::lround(Saturate(expected.r) * 255.0)), int(std::lround(Saturate(expected.g) * 255.0)),
        int(std::lround(Saturate(expected.b) * 255.0))};
    const int got[3] = {r, texel[1], b};
    for (int c = 0; c < 3; ++c)
        if (std::abs(got[c] - want[c]) > tolerance) {
            if (!quiet) std::printf("  got (%d, %d, %d), wanted (%d, %d, %d)\n", got[0], got[1], got[2], want[0], want[1], want[2]);
            return false;
        }
    return true;
}

bool Check(bool condition, const char* what, int& failures)
{
    if (!condition) {
        std::printf("FAILED check: %s\n", what);
        ++failures;
    }
    return condition;
}

int Checks(Game& game)
{
    int failures = 0;
    Texels texels;
    const auto read = [&](const Texture& texture) {
        return ReadBack(game.gpu, texture.texture.Get(), texture.rest, texture.texelBytes, texels);
    };
    const auto at = [&](UINT x, UINT y) { return texels.At(x, y); };
    const auto show = [&](const char* name, UINT x, UINT y) {
        std::printf(" %s (%u, %u, %u)", name, unsigned(at(x, y)[0]), unsigned(at(x, y)[1]), unsigned(at(x, y)[2]));
    };

    // Off: nothing recorded.
    Drawn drawn = DrawFrame(game, game.frame, 0, LayerView::eOff, 100, ViewEncoding::eSdr);
    Check(!drawn.recorded && !std::strcmp(drawn.outcome.why, "off") && !drawn.outcome.before, "off records nothing", failures);

    // ---- depth, reversed: near red, a hundredth green, the far plane black, half way orange; alpha left as it was.
    Paint8(game.frame, 1, false);
    drawn = DrawFrame(game, game.frame, 1, LayerView::eDepth, 100, ViewEncoding::eSdr);
    if (!Check(drawn.recorded && drawn.outcome.before, "depth view recorded", failures)) return failures;
    if (!read(game.frame)) return failures + Fail("read back the frame");
    std::printf("depth view:");
    show("near", 10, 30);
    show("hundredth", 50, 30);
    show("far", 90, 30);
    show("half", 130, 30);
    std::printf("\n");
    Check(Near8(at(10, 30), DepthColour(1.0), 3) && at(10, 30)[0] > 200 && at(10, 30)[1] < 60, "near is red", failures);
    Check(Near8(at(50, 30), DepthColour(0.01), 3) && at(50, 30)[1] > 150, "a hundredth of the way is green", failures);
    Check(Near8(at(90, 30), Colour{}, 1), "the far plane is black", failures);
    Check(Near8(at(130, 30), DepthColour(0.5), 3), "half way is orange", failures);
    Check(at(10, 30)[3] == 200 && at(90, 100)[3] == 200, "the frame's alpha is left as it was", failures);
    // The frame from before the view: DLSS-G's HUD-less image, the picture exactly.
    if (!ReadBack(game.gpu, drawn.outcome.before, kRest, 4, texels)) return failures + Fail("read back the frame before the view");
    bool same = true;
    for (UINT y = 0; y < kHeight && same; ++y)
        for (UINT x = 0; x < kWidth && same; ++x)
            same = at(x, y)[0] == uint8_t(Picture(int(x), int(y), 1)) && at(x, y)[3] == 200;
    Check(same, "the frame from before the view comes back unchanged", failures);

    // ---- depth: not the scene's (grey stripes), direction unknown (as stored), not reversed (1 the far plane).
    drawn = DrawFrame(game, game.frame, 2, LayerView::eDepth, 100, ViewEncoding::eSdr, true, false);
    if (Check(drawn.recorded && read(game.frame), "flat depth view", failures)) {
        const uint8_t* const texel = at(10, 30);
        Check(texel[0] == texel[1] && texel[1] == texel[2] && (std::abs(texel[0] - 26) <= 1 || std::abs(texel[0] - 51) <= 1),
            "no scene depth shows grey stripes", failures);
    }
    drawn = DrawFrame(game, game.frame, 3, LayerView::eDepth, 100, ViewEncoding::eSdr, true, true, false);
    if (Check(drawn.recorded && read(game.frame), "depth of unknown direction", failures))
        Check(Near8(at(130, 30), Colour{0.5, 0.5, 0.5}, 2) && Near8(at(10, 30), Colour{1.0, 1.0, 1.0}, 1),
            "a depth of unknown direction is shown as stored", failures);
    drawn = DrawFrame(game, game.frame, 4, LayerView::eDepth, 100, ViewEncoding::eSdr, true, true, true, false);
    if (Check(drawn.recorded && read(game.frame), "depth not reversed", failures))
        Check(Near8(at(10, 30), Colour{}, 1) && Near8(at(90, 30), Colour{0.95, 0.12, 0.08}, 3),
            "not reversed: 1 is the far plane, 0 the nearest", failures);
    drawn = DrawFrame(game, game.frame, 5, LayerView::eDepth, 100, ViewEncoding::eSdr, false);
    if (Check(drawn.recorded && read(game.frame), "no depth texture", failures))
        Check(at(10, 30)[0] == at(10, 30)[2] && at(10, 30)[0] < 60, "no depth texture shows grey stripes", failures);

    // ---- motion: the top half moves right (red, dim for 4 pixels), the bottom left stands still (black), needles white.
    drawn = DrawFrame(game, game.frame, 6, LayerView::eMotion, 100, ViewEncoding::eSdr);
    if (Check(drawn.recorded && read(game.frame), "motion view recorded", failures)) {
        const double amount = 1.0 - std::exp(-4.0 / 8.0);
        std::printf("motion view:");
        show("moving", 30, 16);
        show("still", 30, 96);
        show("needle", 21, 7);
        std::printf("\n");
        Check(Near8(at(30, 16), Colour{amount, 0.0, 0.0}, 3), "moving right is red, as bright as 4 pixels", failures);
        Check(Near8(at(30, 96), Colour{}, 1), "still is black", failures);
        Check(Near8(at(21, 7), Colour{1.0, 1.0, 1.0}, 2), "the needle runs left from its dot, to where the point was", failures);
        Check(Near8(at(27, 7), Colour{amount, 0.0, 0.0}, 3), "no needle on the side the point moves to", failures);
        Check(Near8(at(23, 7), Colour{1.0, 1.0, 1.0}, 2), "the needle's dot", failures);
    }

    // ---- check: the first frame has no frame before it (grey); the next is green where the vectors explain the
    // picture, red where it stood still and they said it moved, grey where nothing changed.
    Paint8(game.frame, 10, false);
    drawn = DrawFrame(game, game.frame, 10, LayerView::eCheck, 100, ViewEncoding::eSdr);
    if (Check(drawn.recorded && read(game.frame), "check view, first frame", failures))
        Check(Near8(at(50, 20), CheckColour(50, 20, 10, false), 2), "no frame before: grey", failures);
    Paint8(game.frame, 11, false);
    drawn = DrawFrame(game, game.frame, 11, LayerView::eCheck, 100, ViewEncoding::eSdr);
    if (Check(drawn.recorded && read(game.frame), "check view, second frame", failures)) {
        // Every sample lands on a texel's centre, so the filter adds nothing; a few texels may still round apart.
        uint32_t green = 0, red = 0, grey = 0, mismatched = 0;
        for (UINT y = 4; y < kHeight - 4; ++y)
            for (UINT x = 8; x < kWidth - 4; ++x) {
                const Colour expected = CheckColour(x, y, 11, true);
                if (!Near8(at(x, y), expected, 6, false, mismatched >= 5)) ++mismatched;
                const uint8_t* const texel = at(x, y);
                if (y < kHeight / 2 - 3) green += texel[1] > 200 && texel[0] < 60;
                else if (y > kHeight / 2 + 3 && x >= kWidth / 2 + 3) red += texel[0] > 200 && texel[1] < 80;
                else if (y > kHeight / 2 + 3 && x < kWidth / 2 - 3) grey += texel[0] == texel[1] && texel[1] == texel[2];
            }
        std::printf("check view: green %u red %u grey %u, %u texels off the reference\n", green, red, grey, mismatched);
        Check(mismatched <= 8, "the check view is what its formula says, texel by texel", failures);
        Check(green > 2000, "where the vectors explain the picture: green", failures);
        Check(red > 1000, "where it stood still and the vectors said it moved: red", failures);
        Check(grey > 1500, "where nothing changed: grey", failures);
    }
    // A frame that does not follow the last one viewed has no frame before it.
    Paint8(game.frame, 12, false);
    drawn = DrawFrame(game, game.frame, 40, LayerView::eCheck, 100, ViewEncoding::eSdr);
    if (Check(drawn.recorded && read(game.frame), "check view after a gap", failures))
        Check(Near8(at(50, 20), Colour{Picture(50, 20, 12) / 255.0 * 0.35, Picture(50, 20, 12) / 255.0 * 0.35,
            Picture(50, 20, 12) / 255.0 * 0.35}, 2), "after a gap: grey", failures);

    // ---- grid: picture, depth / motion, check, a black line between, opaque whatever the opacity.
    Paint8(game.frame, 13, false);
    drawn = DrawFrame(game, game.frame, 41, LayerView::eGrid, 40, ViewEncoding::eSdr);
    if (Check(drawn.recorded && read(game.frame), "grid recorded", failures)) {
        Check(Near8(at(79, 30), Colour{}, 1) && Near8(at(80, 90), Colour{}, 1) && Near8(at(30, 59), Colour{}, 1),
            "the grid's dark lines", failures);
        const double shade = Picture(20, 20, 13) / 255.0;   // quarter pixel (10, 10) samples the frame at (21, 21)
        Check(Near8(at(10, 10), Colour{shade, shade, shade}, 2), "top left: the picture", failures);
        Check(Near8(at(90, 10), DepthColour(1.0), 3), "top right: the depth, opaque", failures);
        Check(Near8(at(10, 70), Colour{1.0 - std::exp(-2.0 / 4.0), 0.0, 0.0}, 3), "bottom left: the motion vectors", failures);
        Check(at(100, 70)[1] > 150 && at(100, 70)[0] < 80, "bottom right: the check, green where the vectors hold", failures);
    }

    // ---- opacity: half the view over half the frame.
    Paint8(game.frame, 14, false);
    drawn = DrawFrame(game, game.frame, 42, LayerView::eDepth, 50, ViewEncoding::eSdr);
    if (Check(drawn.recorded && read(game.frame), "half opacity", failures)) {
        const double shade = Picture(10, 30, 14) / 255.0;
        const Colour view = DepthColour(1.0);
        Check(Near8(at(10, 30), Colour{(view.r + shade) * 0.5, (view.g + shade) * 0.5, (view.b + shade) * 0.5}, 3),
            "half the view over half the frame", failures);
    }

    // ---- a B8G8R8A8 chain (the common one): the same red, in its byte order.
    Texture bgra;
    if (Check(MakeTexture(game.gpu, kWidth, kHeight, DXGI_FORMAT_B8G8R8A8_UNORM, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_PRESENT, bgra), "B8G8R8A8 frame", failures)) {
        Paint8(bgra, 1, true);
        drawn = DrawFrame(game, bgra, 50, LayerView::eDepth, 100, ViewEncoding::eSdr);
        if (Check(drawn.recorded && read(bgra), "B8G8R8A8 depth view", failures))
            Check(Near8(at(10, 30), DepthColour(1.0), 3, true), "B8G8R8A8: near is red", failures);
    }

    // ---- FP16 (scRGB): the view's colours linear, at 160 nits for white.
    Texture wide;
    if (Check(MakeTexture(game.gpu, kWidth, kHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_PRESENT, wide), "FP16 frame", failures)) {
        for (UINT y = 0; y < kHeight; ++y)
            for (UINT x = 0; x < kWidth; ++x) {
                const uint16_t value = ToHalf(float(Picture(int(x), int(y), 1)) / 255.0f), one = ToHalf(1.0f);
                const uint16_t texel[4] = {value, value, value, one};
                std::memcpy(wide.At(x, y), texel, 8);
            }
        drawn = DrawFrame(game, wide, 51, LayerView::eDepth, 100, ViewEncoding::eScRgb);
        if (Check(drawn.recorded && read(wide), "FP16 depth view", failures)) {
            uint16_t texel[4]{};
            std::memcpy(texel, at(10, 30), 8);
            const Colour expected = Encode(DepthColour(1.0), ViewEncoding::eScRgb);
            std::printf("FP16 near: (%.4f, %.4f, %.4f), wanted (%.4f, %.4f, %.4f)\n", FromHalf(texel[0]), FromHalf(texel[1]),
                FromHalf(texel[2]), expected.r, expected.g, expected.b);
            Check(std::fabs(FromHalf(texel[0]) - expected.r) < 0.01 && std::fabs(FromHalf(texel[1]) - expected.g) < 0.01
                && std::fabs(FromHalf(texel[2]) - expected.b) < 0.01 && expected.r > 1.5, "FP16: near is red, linear, above SDR white",
                failures);
        }
    }

    // ---- HDR10 (PQ on R10G10B10A2).
    Texture pq;
    if (Check(MakeTexture(game.gpu, kWidth, kHeight, DXGI_FORMAT_R10G10B10A2_UNORM, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_PRESENT, pq), "HDR10 frame", failures)) {
        for (UINT y = 0; y < kHeight; ++y)
            for (UINT x = 0; x < kWidth; ++x) {
                const uint32_t value = uint32_t(Picture(int(x), int(y), 1)) * 4u;
                const uint32_t texel = value | (value << 10) | (value << 20) | (3u << 30);
                std::memcpy(pq.At(x, y), &texel, 4);
            }
        drawn = DrawFrame(game, pq, 52, LayerView::eDepth, 100, ViewEncoding::eHdr10);
        if (Check(drawn.recorded && read(pq), "HDR10 depth view", failures)) {
            uint32_t texel = 0;
            std::memcpy(&texel, at(10, 30), 4);
            const double r = (texel & 1023u) / 1023.0, g = ((texel >> 10) & 1023u) / 1023.0, b = ((texel >> 20) & 1023u) / 1023.0;
            const Colour expected = Encode(DepthColour(1.0), ViewEncoding::eHdr10);
            std::printf("HDR10 near: (%.4f, %.4f, %.4f), wanted (%.4f, %.4f, %.4f)\n", r, g, b, expected.r, expected.g, expected.b);
            Check(std::fabs(r - expected.r) < 0.004 && std::fabs(g - expected.g) < 0.004 && std::fabs(b - expected.b) < 0.004
                && expected.r > 0.45 && expected.r < 0.6 && g < r, "HDR10: near is red, in PQ (its red at about 90 nits)", failures);
            Check((texel >> 30) == 3u, "HDR10: the frame's alpha is left as it was", failures);
        }
    }

    // ---- a format the view does not draw into: refused, nothing recorded.
    Texture odd;
    if (Check(MakeTexture(game.gpu, kWidth, kHeight, DXGI_FORMAT_R32_FLOAT, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                  D3D12_RESOURCE_STATE_PRESENT, odd), "R32_FLOAT frame", failures)) {
        drawn = DrawFrame(game, odd, 53, LayerView::eDepth, 100, ViewEncoding::eSdr);
        Check(!drawn.recorded && !std::strcmp(drawn.outcome.why, "format") && !drawn.outcome.before, "R32_FLOAT is refused",
            failures);
    }

    Check(layer_view::Holding(), "the view holds its textures while on", failures);
    layer_view::Release();
    Check(!layer_view::Holding(), "Release lets go of everything", failures);
    // And starts again afterwards.
    Paint8(game.frame, 1, false);
    drawn = DrawFrame(game, game.frame, 60, LayerView::eDepth, 100, ViewEncoding::eSdr);
    if (Check(drawn.recorded && read(game.frame), "drawn again after Release", failures))
        Check(Near8(at(10, 30), DepthColour(1.0), 3), "after Release: near is red", failures);
    layer_view::Release();
    return failures;
}

// With the debug layer on: only errors and worse are kept.
void KeepErrors(ID3D12Device* device)
{
    ComPtr<ID3D12InfoQueue> messages;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&messages))) || !messages) return;
    D3D12_MESSAGE_SEVERITY severities[] = {D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR};
    D3D12_INFO_QUEUE_FILTER filter{};
    filter.AllowList.NumSeverities = UINT(_countof(severities));
    filter.AllowList.pSeverityList = severities;
    messages->PushStorageFilter(&filter);
}

int DebugErrors(ID3D12Device* device)
{
    ComPtr<ID3D12InfoQueue> messages;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&messages))) || !messages) return 0;
    int errors = 0;
    const UINT64 count = messages->GetNumStoredMessages();
    for (UINT64 index = 0; index < count; ++index) {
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
    else if (const int failures = Checks(game)) {
        std::printf("%d checks failed\n", failures);
        result = 1;
    }
    layer_view::Release();
    const int errors = DebugErrors(game.gpu.device.Get());
    if (!result && errors) result = Fail("the view's checks passed, but the debug layer reported errors (listed above)");
    if (!result && g_strayLines) result = Fail("a log line without the layer view's prefix");
    if (!result) std::printf("layer view on WARP: passed\n");
    if (game.gpu.done) CloseHandle(game.gpu.done);
    return result;
}
}

int main()
{
    return Run();
}
