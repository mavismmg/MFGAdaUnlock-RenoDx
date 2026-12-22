#pragma once
// SceneFeed live: texture mip (LOD) bias while the feed's own DLSS upscales (V1.8 mipbias.1). API-free, so the CPU
// tests cover every decision (tests/scene_feed/mip_bias_policy_tests.cpp).
//
// A game rendering at a share of its window picks texture mips for that smaller size, so DLSS has less texture detail
// to work with than the output size needs. NVIDIA's DLSS programming guide (310.x, section 3.5 "Mip-Map Bias") asks the
// engine for
//     DlssMipLevelBias = NativeBias + log2(Render XResolution / Display XResolution) - 1.0 + epsilon
// (Performance, a ratio of 0.5: -2.0), and says to move towards log2(render / display) alone where the full value
// flickers or shows moire. The feed is not the engine: it biases every sampler that looks like a material's, so it
// cannot leave out the high-frequency textures the guide warns about (its 3.5.1), and DLAA, which it leaves alone,
// samples at the output size with no bias. So:
//   auto   log2(render width / output width): textures keep the detail they have at the output size, as with DLAA
//          (Quality -0.58, Balanced -0.79, Performance -1.00, Ultra Performance -1.58)
//   sharp  the guide's full value, auto - 1 (Quality -1.58, Performance -2.00): one mip level sharper, more shimmer
//   off    nothing changes
//   fixed  a number from -3 to 0, used as it is while DLSS upscales
// Whatever the value, it is added to the bias the game's sampler has.
//
// Only while the feed's own DLSS runs and renders below the output size (Quality, Balanced, Performance, Ultra
// Performance; never DLAA or the game's own size). Never on OptiScaler's route (its [Mipmap] MipmapBiasOverride is the
// control there), where the game's own upscaler hands the frame over (its integration biases its textures), or in an
// Unreal Engine game: the feed has its anti-aliasing pass upsample (r.TemporalAA.Upsampling=1), and the engine then
// biases its materials itself by the same log2 (View.MaterialTextureMipBias), so a second bias would double it.
//
// Which samplers: one a material's texture is read through. Direct3D applies a sampler's MipLODBias to SampleLevel as
// well as to Sample, so a pass that reads a chosen mip of a pyramid (bloom, depth pyramids, prefiltered reflections)
// would read another one. Those passes clamp their addressing; a material's texture repeats. So a sampler is biased
// when it minifies with a linear or anisotropic filter, has mips to choose from (MaxLOD above MinLOD), repeats on U or
// V (wrap, mirror or mirror once) and reduces as usual. Comparison (shadow maps), minimum/maximum, point, fixed-LOD,
// clamped and unnormalized samplers are left alone, as is any shape this file cannot read (fail closed).
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>

namespace scene_feed::mip_bias
{
// Values are kept in hundredths of a mip level ("centi"): what the log and the menu show, and the steps a twin sampler
// is made in (a render size a pixel off does not make another one).
enum class Mode : uint32_t { eAuto = 0, eSharp = 1, eOff = 2, eFixed = 3 };
inline constexpr int32_t kFixedMinCenti = -300, kFixedMaxCenti = 0;
// The guide's offset below log2(render / display): one mip level.
inline constexpr int32_t kSharpCenti = -100;

struct Setting
{
    Mode mode = Mode::eAuto;
    int32_t fixedCenti = 0;     // eFixed only
    bool operator==(const Setting& other) const noexcept
    {
        return mode == other.mode && (mode != Mode::eFixed || fixedCenti == other.fixedCenti);
    }
    bool operator!=(const Setting& other) const noexcept { return !(*this == other); }
};

// [SceneFeed] MipBias: auto | sharp | off | a number from -3 to 0 (kept to that range). Anything else is auto.
inline Setting ParseSetting(const wchar_t* text) noexcept
{
    Setting setting;
    if (!text) return setting;
    while (*text && std::iswspace(*text)) ++text;
    if (!_wcsicmp(text, L"sharp")) setting.mode = Mode::eSharp;
    else if (!_wcsicmp(text, L"off")) setting.mode = Mode::eOff;
    else if (*text == L'-' || *text == L'+' || *text == L'.' || (*text >= L'0' && *text <= L'9')) {
        wchar_t* end = nullptr;
        const double value = std::wcstod(text, &end);
        while (end && *end && std::iswspace(*end)) ++end;
        if (end && end != text && !*end && std::isfinite(value)) {
            const double centi = std::round(value * 100.0);
            setting.mode = Mode::eFixed;
            setting.fixedCenti = centi < kFixedMinCenti ? kFixedMinCenti : centi > kFixedMaxCenti ? kFixedMaxCenti : int32_t(centi);
        }
    }
    return setting;
}

// A value as the settings file, the log and the menu write it: "-0.58".
inline void CentiText(int32_t centi, char* text, size_t count) noexcept
{
    if (!text || !count) return;
    const int32_t magnitude = centi < 0 ? -centi : centi;
    std::snprintf(text, count, "%s%d.%02d", centi < 0 ? "-" : "", int(magnitude / 100), int(magnitude % 100));
}
inline void CentiText(int32_t centi, wchar_t* text, size_t count) noexcept
{
    if (!text || !count) return;
    const int32_t magnitude = centi < 0 ? -centi : centi;
    std::swprintf(text, count, L"%ls%d.%02d", centi < 0 ? L"-" : L"", int(magnitude / 100), int(magnitude % 100));
}
// The setting as the settings file writes it: "auto", "sharp", "off" or the number.
inline void SettingText(const Setting& setting, char* text, size_t count) noexcept
{
    if (!text || !count) return;
    switch (setting.mode) {
    case Mode::eSharp: std::snprintf(text, count, "sharp"); break;
    case Mode::eOff: std::snprintf(text, count, "off"); break;
    case Mode::eFixed: CentiText(setting.fixedCenti, text, count); break;
    default: std::snprintf(text, count, "auto"); break;
    }
}

// log2(render width / output width) in hundredths; 0 where the render is not narrower than the output.
inline int32_t RatioCenti(uint32_t renderWidth, uint32_t outputWidth) noexcept
{
    if (!renderWidth || !outputWidth || renderWidth >= outputWidth) return 0;
    return int32_t(std::lround(100.0 * std::log2(double(renderWidth) / double(outputWidth))));
}

// ---------------------------------------------------------------- whether, and how much
struct Inputs
{
    Setting setting;
    bool dlssRunning = false;   // the feed's own DLSS runs (live_policy::DlssState::eRunning)
    bool upscaling = false;     // at Quality, Balanced, Performance or Ultra Performance (not DLAA)
    uint32_t renderWidth = 0, renderHeight = 0, outputWidth = 0, outputHeight = 0;
    bool optiScaler = false;    // OptiScaler's route
    bool gameUpscaler = false;  // the game's own upscaler call hands the frame over (V1.8 game inputs)
    bool unreal = false;        // an Unreal Engine game
};
enum class Why : uint32_t { eApplied = 0, eSettingOff, eOptiScaler, eGameUpscaler, eDlssOff, eNotUpscaling, eUnreal };
inline const char* WhyName(Why why) noexcept
{
    switch (why) {
    case Why::eApplied: return "applied";
    case Why::eSettingOff: return "setting_off";
    case Why::eOptiScaler: return "optiscaler";
    case Why::eGameUpscaler: return "game_upscaler";
    case Why::eDlssOff: return "dlss_off";
    case Why::eNotUpscaling: return "not_upscaling";
    case Why::eUnreal: return "unreal_engine_bias";
    default: return "unknown";
    }
}
struct Decision
{
    int32_t centi = 0;
    Why why = Why::eDlssOff;
};
inline Decision Decide(const Inputs& in) noexcept
{
    Decision out;
    if (in.setting.mode == Mode::eOff) out.why = Why::eSettingOff;
    else if (in.optiScaler) out.why = Why::eOptiScaler;
    else if (in.gameUpscaler) out.why = Why::eGameUpscaler;
    else if (!in.dlssRunning) out.why = Why::eDlssOff;
    else if (!in.upscaling || !in.renderWidth || !in.renderHeight || in.renderWidth >= in.outputWidth
        || in.renderHeight >= in.outputHeight)
        out.why = Why::eNotUpscaling;
    else if (in.unreal) out.why = Why::eUnreal;
    else {
        out.why = Why::eApplied;
        const int32_t ratio = RatioCenti(in.renderWidth, in.outputWidth);
        out.centi = in.setting.mode == Mode::eFixed ? in.setting.fixedCenti
            : in.setting.mode == Mode::eSharp ? ratio + kSharpCenti : ratio;
    }
    return out;
}

// A new value is taken once it was wanted this many frames in a row: a frame DLSS skips, or a render size seen for a
// frame while the game changes resolution, does not swap every sampler there and back.
inline constexpr uint32_t kSettleFrames = 30;
class Settle
{
public:
    int32_t Update(int32_t wanted) noexcept
    {
        if (wanted == taken_) {
            candidate_ = taken_;
            held_ = 0;
        } else if (wanted != candidate_) {
            candidate_ = wanted;
            held_ = 1;
        } else if (++held_ >= kSettleFrames) {
            taken_ = candidate_;
            held_ = 0;
        }
        return taken_;
    }
    int32_t Taken() const noexcept { return taken_; }
    void Reset() noexcept { *this = Settle{}; }
private:
    int32_t taken_ = 0, candidate_ = 0;
    uint32_t held_ = 0;
};

// ---------------------------------------------------------------- which samplers
// D3D11_FILTER and D3D12_FILTER share their encoding: the mip, magnification and minification filters linear (bits 0,
// 2, 4), anisotropic (bit 6, with both of the others linear: 0x55, and Direct3D 12's 0x54 with a point mip filter), and
// the reduction in bits 7-8 (0 standard, 1 comparison, 2 minimum, 3 maximum). Any other bit is a shape this file does
// not know.
inline constexpr uint32_t kFilterMipLinear = 0x1, kFilterMagLinear = 0x4, kFilterMinLinear = 0x10, kFilterAnisotropic = 0x40;
inline constexpr uint32_t kFilterReductionShift = 7, kFilterReductionMask = 0x3;
inline constexpr uint32_t kFilterKnownBits = kFilterMipLinear | kFilterMagLinear | kFilterMinLinear | kFilterAnisotropic
    | (kFilterReductionMask << kFilterReductionShift);
// D3D11_TEXTURE_ADDRESS_MODE and D3D12_TEXTURE_ADDRESS_MODE: 1 wrap, 2 mirror, 3 clamp, 4 border, 5 mirror once.
inline constexpr uint32_t kAddressWrap = 1, kAddressMirror = 2, kAddressClamp = 3, kAddressBorder = 4, kAddressMirrorOnce = 5;
// D3D12_SAMPLER_FLAGS (D3D12_SAMPLER_DESC2): a uint border colour, unnormalized coordinates.
inline constexpr uint32_t kFlagUintBorder = 0x1, kFlagUnnormalized = 0x2;
// D3D11_MIP_LOD_BIAS_MIN / _MAX (Direct3D 12 has the same range).
inline constexpr float kLodBiasMin = -16.0f, kLodBiasMax = 15.99f;

struct Sampler
{
    uint32_t filter = 0;
    uint32_t addressU = 0, addressV = 0, addressW = 0;
    uint32_t flags = 0;         // Direct3D 12's D3D12_SAMPLER_DESC2 only
    float mipLodBias = 0.0f, minLod = 0.0f, maxLod = 0.0f;
};
enum class Verdict : uint32_t
{
    eBias = 0,
    eUnknown,         // a filter, addressing, flag or value this file does not know
    eComparison,      // a shadow map's
    eMinMax,          // minimum or maximum reduction
    ePoint,           // point minification
    eNoMips,          // MaxLOD not above MinLOD: one level, nothing to choose
    eClamped,         // clamps or borders on U and V: a pass's, not a material's
    eUnnormalized,    // unnormalized coordinates
    eCount
};
inline const char* VerdictName(Verdict verdict) noexcept
{
    switch (verdict) {
    case Verdict::eBias: return "biased";
    case Verdict::eUnknown: return "unknown_shape";
    case Verdict::eComparison: return "comparison";
    case Verdict::eMinMax: return "min_max";
    case Verdict::ePoint: return "point";
    case Verdict::eNoMips: return "no_mips";
    case Verdict::eClamped: return "clamped";
    case Verdict::eUnnormalized: return "unnormalized";
    default: return "unknown";
    }
}
inline bool KnownAddress(uint32_t mode) noexcept { return mode >= kAddressWrap && mode <= kAddressMirrorOnce; }
inline bool Repeats(uint32_t mode) noexcept
{
    return mode == kAddressWrap || mode == kAddressMirror || mode == kAddressMirrorOnce;
}
inline Verdict Classify(const Sampler& s) noexcept
{
    if (s.filter & ~kFilterKnownBits) return Verdict::eUnknown;
    const bool anisotropic = (s.filter & kFilterAnisotropic) != 0;
    const bool minLinear = (s.filter & kFilterMinLinear) != 0, magLinear = (s.filter & kFilterMagLinear) != 0;
    if (anisotropic && !(minLinear && magLinear)) return Verdict::eUnknown;
    if (s.flags & ~(kFlagUintBorder | kFlagUnnormalized)) return Verdict::eUnknown;
    if (!KnownAddress(s.addressU) || !KnownAddress(s.addressV) || !KnownAddress(s.addressW)) return Verdict::eUnknown;
    if (std::isnan(s.mipLodBias) || std::isnan(s.minLod) || std::isnan(s.maxLod) || !std::isfinite(s.mipLodBias))
        return Verdict::eUnknown;
    const uint32_t reduction = (s.filter >> kFilterReductionShift) & kFilterReductionMask;
    if (reduction == 1) return Verdict::eComparison;
    if (reduction != 0) return Verdict::eMinMax;
    if (s.flags & kFlagUnnormalized) return Verdict::eUnnormalized;
    if (!minLinear) return Verdict::ePoint;
    if (!(s.maxLod > s.minLod)) return Verdict::eNoMips;
    if (!Repeats(s.addressU) && !Repeats(s.addressV)) return Verdict::eClamped;
    return Verdict::eBias;
}

// The bias a biased sampler carries: the game's own plus `centi`, kept to the range Direct3D accepts.
inline float Biased(float game, int32_t centi) noexcept
{
    const float value = game + float(centi) / 100.0f;
    return value < kLodBiasMin ? kLodBiasMin : value > kLodBiasMax ? kLodBiasMax : value;
}
}
