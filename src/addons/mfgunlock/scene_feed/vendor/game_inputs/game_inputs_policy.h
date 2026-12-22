#pragma once
// Game inputs (V1.8): the decisions of the tap (game_inputs.h) that need no device, for the tests.
//
// What a game hands its upscaler or frame generator is read into one shape (game_inputs::Call, game_inputs.h). The
// conventions every one of these APIs shares, and which the feed relies on:
//   - motion vectors: stored value x the declared scale = pixels at the vector texture's size, from this frame's place
//     to the previous frame's, +Y down (FSR's motionVectorScale, XeSS's velocity scale, DLSS's MV scale; XeSS's NDC
//     velocity turned into that);
//   - jitter: the sub-pixel offset the camera was moved by this frame, in pixels of the render size, as the call gives it;
//   - depth: as stored, with the direction the call's flags declare.
// The feed does not trust the declaration: its audit checks the vectors against the picture (scene_feed/live.cpp).
#include <cmath>
#include <cstdint>
#include <cstring>

namespace game_inputs
{
// Which API a call came through.
enum class Runtime : uint32_t
{
    eNone = 0,
    eFsr = 1,        // FidelityFX API upscale (FSR 3.1, FSR 4): amd_fidelityfx_dx12.dll, the loader, the upscaler module
    eFsr2 = 2,       // FSR 2.1 / 2.2: ffx_fsr2_api_x64.dll
    eFsr3 = 3,       // FSR 3.0: ffx_fsr3_x64.dll's upscale
    eXess = 4,       // XeSS Super Resolution on DirectX 12: libxess.dll
    eXess11 = 5,     // XeSS Super Resolution on DirectX 11: libxess_dx11.dll
    eDlss = 6,       // the game's own DLSS Super Resolution (NGX, no DLSS-G)
    eFsrFg = 7,      // FidelityFX API frame generation, taken over (its prepare dispatch)
    eXefg = 8,       // XeSS frame generation, taken over (its tags and constants)
};
inline constexpr uint32_t kRuntimes = 9;
inline const char* RuntimeName(Runtime runtime) noexcept
{
    switch (runtime) {
    case Runtime::eFsr: return "fsr";
    case Runtime::eFsr2: return "fsr2";
    case Runtime::eFsr3: return "fsr3.0";
    case Runtime::eXess: return "xess";
    case Runtime::eXess11: return "xess_d3d11";
    case Runtime::eDlss: return "dlss";
    case Runtime::eFsrFg: return "fsr_fg";
    case Runtime::eXefg: return "xefg";
    default: return "none";
    }
}
// Frame generation inputs (no upscaler call: nothing to put DLSS in place of).
inline bool FrameGeneration(Runtime runtime) noexcept { return runtime == Runtime::eFsrFg || runtime == Runtime::eXefg; }
// Upscaler calls DLSS may take the place of (never the game's own DLSS).
inline bool Replaceable(Runtime runtime) noexcept
{
    return runtime == Runtime::eFsr || runtime == Runtime::eFsr2 || runtime == Runtime::eFsr3 || runtime == Runtime::eXess
        || runtime == Runtime::eXess11;
}

// ---------------------------------------------------------------- resource states
// D3D12_RESOURCE_STATES of the FidelityFX API's (and FidelityFX SDK 1.0's) resource states. False outside that set.
inline bool FfxState(uint32_t ffx, uint32_t& d3d12) noexcept
{
    switch (ffx) {
    case 1u << 0: d3d12 = 0x0; return true;                  // COMMON
    case 1u << 1: d3d12 = 0x8; return true;                  // UNORDERED_ACCESS
    case 1u << 2: d3d12 = 0x40; return true;                 // COMPUTE_READ -> NON_PIXEL_SHADER_RESOURCE
    case 1u << 3: d3d12 = 0x80; return true;                 // PIXEL_READ -> PIXEL_SHADER_RESOURCE
    case (1u << 2) | (1u << 3): d3d12 = 0xC0; return true;   // PIXEL_COMPUTE_READ
    case 1u << 4: d3d12 = 0x800; return true;                // COPY_SRC -> COPY_SOURCE
    case 1u << 5: d3d12 = 0x400; return true;                // COPY_DEST
    case (1u << 4) | (1u << 2): d3d12 = 0xAC3; return true;  // GENERIC_READ
    case 1u << 6: d3d12 = 0x200; return true;                // INDIRECT_ARGUMENT
    case 1u << 7: d3d12 = 0x0; return true;                  // PRESENT
    case 1u << 8: d3d12 = 0x4; return true;                  // RENDER_TARGET
    default: return false;
    }
}
// FSR 2's (UNORDERED_ACCESS, COMPUTE_READ, COPY_SRC, COPY_DEST, and GENERIC_READ = COPY_SRC | COMPUTE_READ).
inline bool Fsr2State(uint32_t fsr2, uint32_t& d3d12) noexcept
{
    switch (fsr2) {
    case 1u << 0: d3d12 = 0x8; return true;
    case 1u << 1: d3d12 = 0x40; return true;
    case 1u << 2: d3d12 = 0x800; return true;
    case 1u << 3: d3d12 = 0x400; return true;
    case (1u << 2) | (1u << 1): d3d12 = 0xAC3; return true;
    default: return false;
    }
}
// Whether a compute shader may read a resource left in `state` (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE among
// its bits, or GENERIC_READ, which holds it).
inline bool ComputeReadable(uint32_t state) noexcept { return (state & 0x40u) != 0; }
// The FidelityFX API's state for a D3D12_RESOURCE_STATES (the frame handed to a game's present callback). COMMON for
// one it has no name for.
inline uint32_t FfxStateOf(uint32_t d3d12) noexcept
{
    switch (d3d12) {
    case 0x8: return 1u << 1;          // UNORDERED_ACCESS
    case 0x40: return 1u << 2;         // NON_PIXEL_SHADER_RESOURCE -> COMPUTE_READ
    case 0x80: return 1u << 3;         // PIXEL_SHADER_RESOURCE -> PIXEL_READ
    case 0xC0: return (1u << 2) | (1u << 3);
    case 0x800: return 1u << 4;        // COPY_SOURCE
    case 0x400: return 1u << 5;        // COPY_DEST
    case 0xAC3: return (1u << 4) | (1u << 2);   // GENERIC_READ
    case 0x4: return 1u << 8;          // RENDER_TARGET
    default: return 1u << 0;           // COMMON (PRESENT is the same value in D3D12)
    }
}
inline constexpr uint32_t kFfxStatePresent = 1u << 7, kFfxStateComputeRead = 1u << 2;

// ---------------------------------------------------------------- the vectors' declared decoding
// XeSS's velocity: pixels times its velocity scale, or NDC ([-1, 1], y up) times the scale.
inline void XessPixelScale(float scaleX, float scaleY, bool ndc, uint32_t width, uint32_t height, float& outX, float& outY) noexcept
{
    if (!ndc) { outX = scaleX; outY = scaleY; return; }
    outX = scaleX * 0.5f * float(width);
    outY = -scaleY * 0.5f * float(height);
}
// A declared scale the feed can use: finite, not zero, and no larger than 64 screens of motion per stored unit.
inline bool UsableScale(float x, float y) noexcept
{
    return std::isfinite(x) && std::isfinite(y) && x != 0.0f && y != 0.0f && std::fabs(x) < 1.0e6f && std::fabs(y) < 1.0e6f;
}
// The size the vectors are at: the render size, or the output size for display-resolution vectors. A vector texture
// smaller than that is read as far as it goes.
struct Extent { uint32_t width = 0, height = 0; };
inline Extent MotionExtent(bool displayResolution, uint32_t renderWidth, uint32_t renderHeight, uint32_t outputWidth,
    uint32_t outputHeight, uint32_t textureWidth, uint32_t textureHeight) noexcept
{
    Extent extent;
    extent.width = displayResolution && outputWidth ? outputWidth : renderWidth;
    extent.height = displayResolution && outputHeight ? outputHeight : renderHeight;
    if (textureWidth && extent.width > textureWidth) extent.width = textureWidth;
    if (textureHeight && extent.height > textureHeight) extent.height = textureHeight;
    return extent;
}
// Display-resolution vectors when the flags do not say: a vector texture wider than the render size that reaches the
// output's width.
inline bool LooksDisplayResolution(uint32_t textureWidth, uint32_t renderWidth, uint32_t outputWidth) noexcept
{
    return outputWidth && renderWidth < outputWidth && textureWidth >= outputWidth;
}
// A size a call says it rendered at, against the texture it names: plausible when it is not zero and fits the texture.
inline bool FitsTexture(uint32_t width, uint32_t height, uint64_t textureWidth, uint32_t textureHeight) noexcept
{
    return width && height && width <= textureWidth && height <= textureHeight && width <= 16384 && height <= 16384;
}

// ---------------------------------------------------------------- formats of the game's textures
// Format enumerators as numbers (dxgiformat.h), so this header needs no Windows headers.
namespace format
{
inline constexpr uint32_t kR32G32B32A32Typeless = 1, kR32G32B32A32Float = 2, kR16G16B16A16Typeless = 9, kR16G16B16A16Float = 10,
    kR32G32Typeless = 15, kR32G32Float = 16, kR32G8X24Typeless = 19, kD32FloatS8X24 = 20, kR32FloatX8X24Typeless = 21,
    kR10G10B10A2Typeless = 23, kR10G10B10A2Unorm = 24, kR11G11B10Float = 26, kR8G8B8A8Typeless = 27, kR8G8B8A8Unorm = 28,
    kR16G16Typeless = 33, kR16G16Float = 34, kR32Typeless = 39, kD32Float = 40, kR32Float = 41, kR24G8Typeless = 44,
    kD24UnormS8 = 45, kR24UnormX8Typeless = 46, kR8G8Typeless = 48, kR8G8Unorm = 49, kR16Typeless = 53, kD16Unorm = 55,
    kR16Unorm = 56, kB8G8R8A8Unorm = 87, kB8G8R8A8Typeless = 90;
}
// The typed format a shader reads a colour texture of the game's through: the texture's own, or for a typeless one the
// float (or UNORM) member of its family. 0: none known.
inline uint32_t TypedColor(uint32_t textureFormat) noexcept
{
    using namespace format;
    switch (textureFormat) {
    case kR16G16B16A16Typeless: return kR16G16B16A16Float;
    case kR32G32B32A32Typeless: return kR32G32B32A32Float;
    case kR8G8B8A8Typeless: return kR8G8B8A8Unorm;
    case kR10G10B10A2Typeless: return kR10G10B10A2Unorm;
    case kB8G8R8A8Typeless: return kB8G8R8A8Unorm;
    case kR16G16Typeless: return kR16G16Float;
    case kR32G32Typeless: return kR32G32Float;
    case kR8G8Typeless: return kR8G8Unorm;
    default: return textureFormat;
    }
}
// The format a shader reads the depth of a depth texture of the game's through: a one-channel float or UNORM texture as
// itself, a depth format's depth plane as its typed read format. 0: no depth format.
inline uint32_t DepthRead(uint32_t textureFormat) noexcept
{
    using namespace format;
    switch (textureFormat) {
    case kR32Float: case kR32Typeless: case kD32Float: return kR32Float;
    case kR16Unorm: case kR16Typeless: case kD16Unorm: return kR16Unorm;
    case kR32G8X24Typeless: case kD32FloatS8X24: case kR32FloatX8X24Typeless: return kR32FloatX8X24Typeless;
    case kR24G8Typeless: case kD24UnormS8: case kR24UnormX8Typeless: return kR24UnormX8Typeless;
    default: return 0;
    }
}
// The FidelityFX API's surface format (FfxApiSurfaceFormat, whose list has a gap after R9G9B9E5) of a swap chain's
// or a game's colour texture. 0 (UNKNOWN) for any other.
inline uint32_t FfxSurfaceFormat(uint32_t dxgi) noexcept
{
    using namespace format;
    switch (dxgi) {
    case kR32G32B32A32Typeless: return 1;
    case kR32G32B32A32Float: return 3;
    case kR16G16B16A16Float: return 4;
    case kR8G8B8A8Typeless: return 9;
    case kR8G8B8A8Unorm: return 10;
    case 29: return 12;                       // R8G8B8A8_UNORM_SRGB
    case kB8G8R8A8Typeless: return 13;
    case kB8G8R8A8Unorm: return 14;
    case 91: return 15;                       // B8G8R8A8_UNORM_SRGB
    case kR11G11B10Float: return 16;
    case kR10G10B10A2Unorm: return 17;
    case kR16G16Float: return 18;
    case kR16G16B16A16Typeless: return 30;
    case kR10G10B10A2Typeless: return 32;
    default: return 0;
    }
}
// The typeless family a copy of a depth texture of the game's is made in (CopyTextureRegion needs one family). 0: none.
inline uint32_t DepthFamily(uint32_t textureFormat) noexcept
{
    using namespace format;
    switch (textureFormat) {
    case kR32Float: case kR32Typeless: case kD32Float: return kR32Typeless;
    case kR16Unorm: case kR16Typeless: case kD16Unorm: return kR16Typeless;
    case kR32G8X24Typeless: case kD32FloatS8X24: case kR32FloatX8X24Typeless: return kR32G8X24Typeless;
    case kR24G8Typeless: case kD24UnormS8: case kR24UnormX8Typeless: return kR24G8Typeless;
    default: return 0;
    }
}

// ---------------------------------------------------------------- the camera of frame generation inputs
// 4 x 4 matrices here are row-major for row vectors (clip = [x y z 1] * view * projection), as XeFG's constants are.
inline void Multiply(const double a[16], const double b[16], double out[16]) noexcept
{
    double result[16]{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += a[r * 4 + k] * b[k * 4 + c];
            result[r * 4 + c] = sum;
        }
    std::memcpy(out, result, sizeof(result));
}
// Gauss-Jordan with partial pivoting. False when the matrix has no inverse worth the name.
inline bool Invert(const double in[16], double out[16]) noexcept
{
    double a[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) a[r][c] = in[r * 4 + c];
        a[r][4 + r] = 1.0;
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[pivot][c])) pivot = r;
        if (!(std::fabs(a[pivot][c]) > 1e-12)) return false;
        if (pivot != c)
            for (int k = 0; k < 8; ++k) { const double t = a[c][k]; a[c][k] = a[pivot][k]; a[pivot][k] = t; }
        const double scale = 1.0 / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= scale;
        for (int r = 0; r < 4; ++r) {
            if (r == c || a[r][c] == 0.0) continue;
            const double factor = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= factor * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] = a[r][4 + c];
            if (!std::isfinite(out[r * 4 + c])) return false;
        }
    return true;
}

// A camera of one frame: view and projection, row vectors.
struct Camera
{
    double view[16]{};
    double projection[16]{};
    bool known = false;
};
// XeFG's constants: a view that holds a rigid motion and a projection that divides by its depth. Games that hand the
// two over in each other's place (xess/motion_fill.h, Witcher) are taken the other way round.
inline bool Perspective(const double m[16]) noexcept { return std::fabs(m[15]) < 1e-6 && std::fabs(m[11]) > 1e-6; }
inline bool Rigid(const double m[16]) noexcept { return std::fabs(m[15] - 1.0) < 1e-3 && std::fabs(m[3]) < 1e-6 && std::fabs(m[7]) < 1e-6 && std::fabs(m[11]) < 1e-6; }
inline bool CameraFromMatrices(const float view[16], const float projection[16], Camera& out) noexcept
{
    out = Camera{};
    double v[16], p[16];
    for (int i = 0; i < 16; ++i) {
        v[i] = view[i];
        p[i] = projection[i];
        if (!std::isfinite(v[i]) || !std::isfinite(p[i])) return false;
    }
    if (Rigid(p) && Perspective(v)) {   // swapped
        std::memcpy(out.view, p, sizeof(p));
        std::memcpy(out.projection, v, sizeof(v));
    } else if (Rigid(v) && Perspective(p)) {
        std::memcpy(out.view, v, sizeof(v));
        std::memcpy(out.projection, p, sizeof(p));
    } else return false;
    out.known = true;
    return true;
}
// A camera from its place and axes in the world (FSR's camera information) and its lens: the view puts the camera's
// right, up and forward on +X, +Y and +Z, the projection divides by the distance along forward. `depth` maps that
// distance to the stored depth as the game's flags say: [0, 1] from near to far, the other way round when inverted,
// and with the far plane at infinity when infinite.
inline bool CameraFromAxes(const float position[3], const float up[3], const float right[3], const float forward[3], float fovY,
    float aspect, float nearPlane, float farPlane, bool inverted, bool infinite, Camera& out) noexcept
{
    out = Camera{};
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(position[i]) || !std::isfinite(up[i]) || !std::isfinite(right[i]) || !std::isfinite(forward[i])) return false;
    if (!(fovY > 0.01f && fovY < 3.1f) || !(aspect > 0.05f && aspect < 20.0f) || !(nearPlane > 0.0f)) return false;
    if (!infinite && !(farPlane > nearPlane)) infinite = true;
    // View (row vectors): [x y z 1] * view = ((p - c) . right, (p - c) . up, (p - c) . forward, 1).
    double* v = out.view;
    for (int i = 0; i < 3; ++i) {
        v[i * 4 + 0] = right[i];
        v[i * 4 + 1] = up[i];
        v[i * 4 + 2] = forward[i];
        v[i * 4 + 3] = 0.0;
    }
    double dot[3] = {0.0, 0.0, 0.0};
    for (int i = 0; i < 3; ++i) {
        dot[0] += double(position[i]) * right[i];
        dot[1] += double(position[i]) * up[i];
        dot[2] += double(position[i]) * forward[i];
    }
    v[12] = -dot[0];
    v[13] = -dot[1];
    v[14] = -dot[2];
    v[15] = 1.0;
    // Projection: x / (z tan(fov x / 2)), y / (z tan(fov y / 2)), stored depth = a + b / z.
    const double y = 1.0 / std::tan(double(fovY) * 0.5);
    const double x = y / double(aspect);
    double a = 0.0, b = 0.0;   // stored depth as clip z / clip w = a + b / z
    const double n = nearPlane, f = farPlane;
    if (infinite) {
        if (inverted) { a = 0.0; b = n; }           // 1 at near, 0 at infinity
        else { a = 1.0; b = -n; }                   // 0 at near, 1 at infinity
    } else if (inverted) { a = -n / (f - n); b = n * f / (f - n); }
    else { a = f / (f - n); b = -n * f / (f - n); }
    double* p = out.projection;
    for (int i = 0; i < 16; ++i) p[i] = 0.0;
    p[0] = x;
    p[5] = y;
    p[10] = a;
    p[11] = 1.0;
    p[14] = b;
    out.known = true;
    return true;
}
// The previous frame's clip-space position of this frame's (x, y, depth), in live::FeedFrame::camera's form (column
// vectors, normalised so that the last coefficient is 1): x' = (c0 x + c1 y + c2 d + c3) / w,
// y' = (c4 x + c5 y + c6 d + c7) / w, w = c8 x + c9 y + c10 d + 1. False when either camera cannot be inverted.
inline bool ClipToPrevClip(const Camera& now, const Camera& before, float out[11]) noexcept
{
    if (!now.known || !before.known) return false;
    double nowViewProjection[16], beforeViewProjection[16], inverse[16], rows[16];
    Multiply(now.view, now.projection, nowViewProjection);
    Multiply(before.view, before.projection, beforeViewProjection);
    if (!Invert(nowViewProjection, inverse)) return false;
    Multiply(inverse, beforeViewProjection, rows);   // [x y d 1] * rows = previous clip
    // Column form: x' = sum_k rows[k][0] * v_k, and so on; w' is column 3.
    const double w = rows[15];
    if (!(std::fabs(w) > 1e-12)) return false;
    const double c[11] = {
        rows[0] / w, rows[4] / w, rows[8] / w, rows[12] / w,
        rows[1] / w, rows[5] / w, rows[9] / w, rows[13] / w,
        rows[3] / w, rows[7] / w, rows[11] / w,
    };
    for (int i = 0; i < 11; ++i) {
        if (!std::isfinite(c[i])) return false;
        out[i] = float(c[i]);
    }
    return true;
}
// The same as a CPU check (the tests): where (x, y, d) of this frame was in the previous frame's NDC.
inline bool ApplyClipToPrevClip(const float c[11], float x, float y, float d, float& previousX, float& previousY) noexcept
{
    const float w = c[8] * x + c[9] * y + c[10] * d + 1.0f;
    if (!(std::fabs(w) > 1e-9f)) return false;
    previousX = (c[0] * x + c[1] * y + c[2] * d + c[3]) / w;
    previousY = (c[4] * x + c[5] * y + c[6] * d + c[7]) / w;
    return std::isfinite(previousX) && std::isfinite(previousY);
}

// ---------------------------------------------------------------- frame generation taken over
// Whether the swap chain an API is about to create should be the plain one the tap makes for the feed (the game's
// frame generation taken over) rather than the API's own. Every condition is the feed's except the switch.
struct TakeoverInputs
{
    bool switchOn = false;      // [SceneFeed] GameFgTakeover
    bool feedWanted = false;    // the feed may act in this process (live::Wanted)
    bool dlssgSeat = false;     // the DLSS-G seat can run on this device (files found, an NVIDIA adapter)
    bool d3d12 = false;         // the call is a DirectX 12 one with a command queue
};
inline const char* TakeoverRefusal(const TakeoverInputs& in) noexcept
{
    if (!in.switchOn) return "switched_off";
    if (!in.feedWanted) return "feed_off";
    if (!in.d3d12) return "not_d3d12";
    if (!in.dlssgSeat) return "no_dlssg_seat";
    return nullptr;
}
}
