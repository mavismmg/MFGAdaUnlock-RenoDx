#pragma once
// SceneFeed Step 0: the D3D11 census observer's API-free decisions, tested on the CPU
// (tests/scene_feed/census_policy_tests.cpp). The output format they serve is documented in CENSUS-FORMAT.md beside the
// Step 0 worktree. Nothing here touches a device.
#include <dxgiformat.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <vector>

namespace scene_feed::census_policy
{
inline constexpr uint32_t kDumpTargetWidth = 960;
inline constexpr size_t kMaxMatricesPerFrame = 256;
inline constexpr size_t kMaxVelocityCandidates = 6;
inline constexpr uint32_t kBurstFrames = 3;
// A frame this light on the main depth target is a menu or a loading screen, not worth a burst.
inline constexpr uint32_t kMinDepthDrawsForBurst = 50;

struct Schedule
{
    uint32_t timelineEveryFrames = 300;
    uint32_t maxTimelines = 48;
    double firstBurstSeconds = 30.0;
    double burstEverySeconds = 15.0;
    uint32_t maxBursts = 24;
};

enum class DumpKind : uint32_t { eLuma = 0, eDepth = 1, eRg = 2 };
inline const char* DumpKindName(DumpKind kind) noexcept
{
    switch (kind)
    {
    case DumpKind::eLuma: return "luma";
    case DumpKind::eDepth: return "depth";
    case DumpKind::eRg: return "rg";
    }
    return "unknown";
}

// Ranked: a higher value is written first when a frame has more candidates than the file keeps.
enum class MatrixClass : uint32_t { eNone = 0, eRigid = 1, eNearIdentity = 2, eViewProj = 3, ePerspective = 4 };
inline const char* MatrixClassName(MatrixClass value) noexcept
{
    switch (value)
    {
    case MatrixClass::eRigid: return "rigid";
    case MatrixClass::eNearIdentity: return "near_identity";
    case MatrixClass::eViewProj: return "viewproj";
    case MatrixClass::ePerspective: return "perspective";
    default: return "none";
    }
}

namespace detail
{
inline bool Zero(float value, float tolerance = 1e-4f) noexcept { return std::fabs(value) <= tolerance; }

// `at(row, column)` reads the matrix; passing it transposed tests the other storage order.
template<class At> bool PerspectivePattern(const At& at) noexcept
{
    return Zero(at(0, 1)) && Zero(at(0, 2)) && Zero(at(0, 3)) && Zero(at(1, 0)) && Zero(at(1, 2)) && Zero(at(1, 3))
        && Zero(at(3, 0)) && Zero(at(3, 1)) && Zero(at(3, 3))
        && std::fabs(std::fabs(at(2, 3)) - 1.0f) <= 1e-3f
        && !Zero(at(0, 0)) && !Zero(at(1, 1)) && (!Zero(at(3, 2)) || !Zero(at(2, 2)));
}

template<class At> bool OrthonormalRotation(const At& at) noexcept
{
    for (int a = 0; a < 3; ++a)
        for (int b = a; b < 3; ++b)
        {
            const float dot = at(a, 0) * at(b, 0) + at(a, 1) * at(b, 1) + at(a, 2) * at(b, 2);
            if (std::fabs(dot - (a == b ? 1.0f : 0.0f)) > 0.01f) return false;
        }
    return true;
}
}

inline MatrixClass ClassifyMatrix(const float (&m)[16]) noexcept
{
    bool any = false;
    for (const float value : m)
    {
        if (!std::isfinite(value) || std::fabs(value) > 1e7f) return MatrixClass::eNone;
        any = any || value != 0.0f;
    }
    if (!any) return MatrixClass::eNone;
    const auto at = [&m](int row, int column) noexcept { return m[row * 4 + column]; };
    const auto flipped = [&m](int row, int column) noexcept { return m[column * 4 + row]; };

    // A current-to-previous clip matrix is the identity when the camera is still.
    bool identity = true;
    for (int row = 0; row < 4 && identity; ++row)
        for (int column = 0; column < 4; ++column)
            if (std::fabs(at(row, column) - (row == column ? 1.0f : 0.0f)) > 0.5f) { identity = false; break; }
    if (identity) return MatrixClass::eNearIdentity;

    if (detail::PerspectivePattern(at) || detail::PerspectivePattern(flipped)) return MatrixClass::ePerspective;

    const bool affineRow = detail::Zero(at(0, 3)) && detail::Zero(at(1, 3)) && detail::Zero(at(2, 3))
        && std::fabs(at(3, 3) - 1.0f) <= 1e-4f;
    const bool affineColumn = detail::Zero(at(3, 0)) && detail::Zero(at(3, 1)) && detail::Zero(at(3, 2))
        && std::fabs(at(3, 3) - 1.0f) <= 1e-4f;
    if ((affineRow || affineColumn) && detail::OrthonormalRotation(at)) return MatrixClass::eRigid;

    // clip.w is the view-space forward distance, so one of these is the camera's unit forward axis in a view-projection.
    const float rowLength = std::sqrt(at(3, 0) * at(3, 0) + at(3, 1) * at(3, 1) + at(3, 2) * at(3, 2));
    const float columnLength = std::sqrt(at(0, 3) * at(0, 3) + at(1, 3) * at(1, 3) + at(2, 3) * at(2, 3));
    if (std::fabs(rowLength - 1.0f) <= 0.01f || std::fabs(columnLength - 1.0f) <= 0.01f) return MatrixClass::eViewProj;
    return MatrixClass::eNone;
}

inline float HalfToFloat(uint16_t half) noexcept
{
    const uint32_t sign = uint32_t(half & 0x8000u) << 16;
    int exponent = (half >> 10) & 0x1F;
    uint32_t mantissa = half & 0x3FFu;
    uint32_t bits = sign;
    if (exponent == 31) bits |= 0x7F800000u | (mantissa << 13);
    else if (exponent != 0) bits |= (uint32_t(exponent + 112) << 23) | (mantissa << 13);
    else if (mantissa != 0)
    {
        exponent = -14;
        while (!(mantissa & 0x400u)) { mantissa <<= 1; --exponent; }
        bits |= (uint32_t(exponent + 127) << 23) | ((mantissa & 0x3FFu) << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// Bytes per texel of a format a dump can read, 0 for the others. Depth-stencil views and their typeless parents share a layout.
inline uint32_t TexelBytes(DXGI_FORMAT format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
        return 2;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_R24G8_TYPELESS:
        return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS:
        return 8;
    default:
        return 0;
    }
}

inline bool DepthOf(DXGI_FORMAT format, const uint8_t* texel, float& out) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS:
        std::memcpy(&out, texel, sizeof(out));
        return true;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_R24G8_TYPELESS:
    {
        uint32_t value = 0;
        std::memcpy(&value, texel, sizeof(value));
        out = float(double(value & 0x00FFFFFFu) / 16777215.0);
        return true;
    }
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
    {
        uint16_t value = 0;
        std::memcpy(&value, texel, sizeof(value));
        out = float(value) / 65535.0f;
        return true;
    }
    default:
        return false;
    }
}

// The values a shader would read from the first two channels. Typeless formats are refused: the view's format decides.
inline bool RgOf(DXGI_FORMAT format, const uint8_t* texel, float& r, float& g) noexcept
{
    const auto half = [texel](int index) noexcept {
        uint16_t value = 0;
        std::memcpy(&value, texel + index * 2, sizeof(value));
        return value;
    };
    switch (format)
    {
    case DXGI_FORMAT_R8G8_UNORM:
        r = float(texel[0]) / 255.0f; g = float(texel[1]) / 255.0f;
        return true;
    case DXGI_FORMAT_R8G8_SNORM:
        r = std::max(float(int8_t(texel[0])) / 127.0f, -1.0f); g = std::max(float(int8_t(texel[1])) / 127.0f, -1.0f);
        return true;
    case DXGI_FORMAT_R16G16_UNORM:
        r = float(half(0)) / 65535.0f; g = float(half(1)) / 65535.0f;
        return true;
    case DXGI_FORMAT_R16G16_SNORM:
        r = std::max(float(int16_t(half(0))) / 32767.0f, -1.0f); g = std::max(float(int16_t(half(1))) / 32767.0f, -1.0f);
        return true;
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT:
        r = HalfToFloat(half(0)); g = HalfToFloat(half(1));
        return true;
    case DXGI_FORMAT_R32G32_FLOAT:
        std::memcpy(&r, texel, sizeof(r)); std::memcpy(&g, texel + 4, sizeof(g));
        return true;
    default:
        return false;
    }
}

// Rec.709 weights on the stored values, in 0..1 (the census compares frames with each other, nothing more).
inline bool LumaOf(DXGI_FORMAT format, const uint8_t* texel, float& out) noexcept
{
    const auto weigh = [&out](float r, float g, float b) noexcept {
        out = std::clamp(0.2126f * r + 0.7152f * g + 0.0722f * b, 0.0f, 1.0f);
        return true;
    };
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return weigh(float(texel[0]) / 255.0f, float(texel[1]) / 255.0f, float(texel[2]) / 255.0f);
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return weigh(float(texel[2]) / 255.0f, float(texel[1]) / 255.0f, float(texel[0]) / 255.0f);
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
    {
        uint32_t value = 0;
        std::memcpy(&value, texel, sizeof(value));
        return weigh(float(value & 0x3FFu) / 1023.0f, float((value >> 10) & 0x3FFu) / 1023.0f, float((value >> 20) & 0x3FFu) / 1023.0f);
    }
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    {
        uint16_t channel[3]{};
        std::memcpy(channel, texel, sizeof(channel));
        return weigh(HalfToFloat(channel[0]), HalfToFloat(channel[1]), HalfToFloat(channel[2]));
    }
    default:
        return false;
    }
}

inline bool SupportsKind(DumpKind kind, DXGI_FORMAT format) noexcept
{
    const uint8_t zero[16]{};
    float a = 0.0f, b = 0.0f;
    switch (kind)
    {
    case DumpKind::eLuma: return LumaOf(format, zero, a);
    case DumpKind::eDepth: return DepthOf(format, zero, a);
    case DumpKind::eRg: return RgOf(format, zero, a, b);
    }
    return false;
}

inline uint32_t Decimation(uint32_t sourceWidth) noexcept { return std::max<uint32_t>(1u, sourceWidth / kDumpTargetWidth); }

// `source` is a mapped subresource: `rowPitch` bytes per row, `height` rows. Output rows are tightly packed, top first.
// False when the format can't be read for this kind, or the size is empty. Exceptions from the allocation are the caller's.
inline bool Decimate(DumpKind kind, const uint8_t* source, size_t rowPitch, uint32_t sourceWidth, uint32_t sourceHeight,
    DXGI_FORMAT format, uint32_t decimation, std::vector<uint8_t>& out, uint32_t& width, uint32_t& height)
{
    const uint32_t texelBytes = TexelBytes(format);
    if (!source || !texelBytes || !decimation || !SupportsKind(kind, format)) return false;
    width = sourceWidth / decimation;
    height = sourceHeight / decimation;
    if (!width || !height) return false;
    const size_t outputBytes = kind == DumpKind::eLuma ? 1 : kind == DumpKind::eDepth ? 4 : 8;
    out.resize(size_t(width) * height * outputBytes);
    uint8_t* write = out.data();
    for (uint32_t y = 0; y < height; ++y)
    {
        const uint8_t* const row = source + size_t(y) * decimation * rowPitch;
        for (uint32_t x = 0; x < width; ++x)
        {
            if (kind == DumpKind::eLuma)
            {
                float sum = 0.0f;
                for (uint32_t blockY = 0; blockY < decimation; ++blockY)
                {
                    const uint8_t* texel = row + size_t(blockY) * rowPitch + size_t(x) * decimation * texelBytes;
                    for (uint32_t blockX = 0; blockX < decimation; ++blockX, texel += texelBytes)
                    {
                        float value = 0.0f;
                        LumaOf(format, texel, value);
                        sum += value;
                    }
                }
                *write++ = uint8_t(std::clamp(sum / float(decimation * decimation) * 255.0f + 0.5f, 0.0f, 255.0f));
                continue;
            }
            const uint8_t* const texel = row + size_t(x) * decimation * texelBytes;
            if (kind == DumpKind::eDepth)
            {
                float value = 0.0f;
                DepthOf(format, texel, value);
                std::memcpy(write, &value, sizeof(value));
                write += sizeof(value);
            }
            else
            {
                float r = 0.0f, g = 0.0f;
                RgOf(format, texel, r, g);
                std::memcpy(write, &r, sizeof(r));
                std::memcpy(write + 4, &g, sizeof(g));
                write += 8;
            }
        }
    }
    return true;
}

inline constexpr size_t kDumpHeaderBytes = 64;

inline std::vector<uint8_t> BuildDump(DumpKind kind, uint32_t width, uint32_t height, uint32_t sourceWidth, uint32_t sourceHeight,
    uint32_t sourceFormat, uint32_t decimation, int32_t pass, uint64_t frame, uint64_t resource, const std::vector<uint8_t>& pixels)
{
    std::vector<uint8_t> file(kDumpHeaderBytes + pixels.size(), uint8_t(0));
    std::memcpy(file.data(), "SFDUMP1", 8);   // the terminator is the eighth byte
    const auto u32 = [&file](size_t offset, uint32_t value) noexcept { std::memcpy(file.data() + offset, &value, sizeof(value)); };
    const auto u64 = [&file](size_t offset, uint64_t value) noexcept { std::memcpy(file.data() + offset, &value, sizeof(value)); };
    u32(8, uint32_t(kind));
    u32(12, width);
    u32(16, height);
    u32(20, sourceWidth);
    u32(24, sourceHeight);
    u32(28, sourceFormat);
    u32(32, decimation);
    u32(36, static_cast<uint32_t>(pass));
    u64(40, frame);
    u64(48, resource);
    if (!pixels.empty()) std::memcpy(file.data() + kDumpHeaderBytes, pixels.data(), pixels.size());
    return file;
}

inline bool AspectMatches(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight) noexcept
{
    if (!width || !height || !outputWidth || !outputHeight) return false;
    const double aspect = double(width) / double(height), output = double(outputWidth) / double(outputHeight);
    return std::fabs(aspect - output) <= output * 0.01;
}
// A quarter of the output's width is the lowest render scale worth considering (and rules out most shadow and blur targets).
inline bool LargeEnough(uint32_t width, uint32_t outputWidth) noexcept { return uint64_t(width) * 4 >= outputWidth; }

// A triangle (3), a strip quad (4), or a two-triangle quad (6, which is what Unity draws).
inline bool FullscreenDraw(uint32_t vertices, uint32_t instances) noexcept { return vertices <= 6 && instances <= 1; }

// Such a draw with the scene's depth bound is a full-screen pass, or an object of the scene's made of one quad (grass, a
// sign, a road marking, a letter): Krypta FM draws about 650 of those a frame, a third of its scene. An object compares
// its depth with the scene's (`compares`: the test is on, and neither ALWAYS nor NEVER nor NOT_EQUAL). Most passes do
// not. Those that do, a deferred renderer's lighting and a copy whose author left the test on, read a picture of the
// scene (`readsPicture`: PictureFormat, drawn into, the scene's size).
inline bool SceneQuad(bool compares, bool readsPicture) noexcept { return compares && !readsPicture; }

// Three colours or more: a picture or a deferred renderer's surfaces. Depth, vectors and ambient occlusion are none;
// objects read those too, and Unity leaves them bound for the draws that follow.
inline bool PictureFormat(DXGI_FORMAT format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return true;
    default:
        return false;
    }
}

inline bool IsTwoChannelFormat(DXGI_FORMAT format) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT:
        return true;
    default:
        return false;
    }
}
// RGBA16F is usually scene colour. As a second or later target of a real geometry pass it can be velocity (Witcher 3's is).
inline bool IsVelocityCandidate(DXGI_FORMAT viewFormat, uint32_t targetSlot, uint32_t passDraws) noexcept
{
    if (IsTwoChannelFormat(viewFormat)) return true;
    return viewFormat == DXGI_FORMAT_R16G16B16A16_FLOAT && targetSlot >= 1 && passDraws >= kMinDepthDrawsForBurst;
}

// Modules: anti-cheat running in this process, which refuses the census. Paths: files or folders beside the executable or in
// its three parents, which are only recorded (census_common.h).
inline constexpr const wchar_t* kAntiCheatModules[] = {
    L"EasyAntiCheat_x64.dll", L"EasyAntiCheat_EOS.dll", L"EasyAntiCheat.dll", L"BEClient_x64.dll", L"BEClient.dll",
    L"xhunter1.dll", L"npggNT64.des", L"vgc.exe",
};
inline constexpr const wchar_t* kAntiCheatPaths[] = {
    L"EasyAntiCheat", L"EasyAntiCheat_EOS", L"BattlEye", L"start_protected_game.exe", L"BEService_x64.exe",
    L"EasyAntiCheat_EOS_Setup.exe", L"GameGuard", L"XIGNCODE", L"PnkBstrA.exe",
};
}
