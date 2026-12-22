// mipbias.1: the scene feed's texture mip bias while its DLSS upscales (scene_feed/mip_bias_policy.h): the setting, the
// value for each DLSS mode, when it is not applied, its settling, and which sampler shapes are biased.
#include "scene_feed/mip_bias_policy.h"
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

using namespace scene_feed::mip_bias;

namespace
{
int failures = 0;
void Check(bool condition, const std::string& what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++failures;
}

Inputs Upscaling(uint32_t renderWidth, uint32_t renderHeight, uint32_t outputWidth, uint32_t outputHeight, Setting setting = {})
{
    Inputs in;
    in.setting = setting;
    in.dlssRunning = true;
    in.upscaling = true;
    in.renderWidth = renderWidth;
    in.renderHeight = renderHeight;
    in.outputWidth = outputWidth;
    in.outputHeight = outputHeight;
    return in;
}

// A material's sampler as Unity and most engines make it: trilinear or anisotropic, wrapping, every mip.
Sampler Material(uint32_t filter = 0x15)
{
    Sampler s;
    s.filter = filter;
    s.addressU = s.addressV = s.addressW = kAddressWrap;
    s.minLod = 0.0f;
    s.maxLod = 3.402823466e+38f;
    return s;
}

void Settings()
{
    Check(ParseSetting(nullptr).mode == Mode::eAuto, "no value is auto");
    Check(ParseSetting(L"").mode == Mode::eAuto, "an empty value is auto");
    Check(ParseSetting(L"auto").mode == Mode::eAuto && ParseSetting(L"AUTO").mode == Mode::eAuto, "auto, any case");
    Check(ParseSetting(L"sharp").mode == Mode::eSharp && ParseSetting(L" Sharp").mode == Mode::eSharp, "sharp");
    Check(ParseSetting(L"off").mode == Mode::eOff && ParseSetting(L"OFF").mode == Mode::eOff, "off");
    const Setting half = ParseSetting(L"-0.5");
    Check(half.mode == Mode::eFixed && half.fixedCenti == -50, "-0.5 is fixed at -50");
    const Setting two = ParseSetting(L"-2.25 ");
    Check(two.mode == Mode::eFixed && two.fixedCenti == -225, "-2.25 with a trailing space is fixed at -225");
    Check(ParseSetting(L"-7").fixedCenti == kFixedMinCenti, "-7 is kept to -3");
    Check(ParseSetting(L"1.5").fixedCenti == kFixedMaxCenti && ParseSetting(L"1.5").mode == Mode::eFixed, "1.5 is kept to 0");
    Check(ParseSetting(L"0").mode == Mode::eFixed && ParseSetting(L"0").fixedCenti == 0, "0 is a fixed 0");
    Check(ParseSetting(L"-0.5x").mode == Mode::eAuto, "a number with text after it is auto");
    Check(ParseSetting(L"sharper").mode == Mode::eAuto, "an unknown word is auto");
    Check(ParseSetting(L"nan").mode == Mode::eAuto, "nan is auto");

    Check(Setting{} == ParseSetting(L"auto"), "settings compare by mode");
    Check(ParseSetting(L"-0.5") != ParseSetting(L"-0.75"), "fixed settings compare by value");
    Setting autoWithValue;
    autoWithValue.fixedCenti = -40;
    Check(autoWithValue == Setting{}, "a value is ignored outside fixed");

    char text[16]{};
    SettingText(ParseSetting(L"auto"), text, sizeof(text));
    Check(!std::strcmp(text, "auto"), "auto is written as auto");
    SettingText(ParseSetting(L"sharp"), text, sizeof(text));
    Check(!std::strcmp(text, "sharp"), "sharp is written as sharp");
    SettingText(ParseSetting(L"off"), text, sizeof(text));
    Check(!std::strcmp(text, "off"), "off is written as off");
    SettingText(ParseSetting(L"-0.5"), text, sizeof(text));
    Check(!std::strcmp(text, "-0.50"), "-0.5 is written as -0.50");
    CentiText(-58, text, sizeof(text));
    Check(!std::strcmp(text, "-0.58"), "-58 reads -0.58");
    CentiText(-158, text, sizeof(text));
    Check(!std::strcmp(text, "-1.58"), "-158 reads -1.58");
    CentiText(0, text, sizeof(text));
    Check(!std::strcmp(text, "0.00"), "0 reads 0.00");
    CentiText(-5, text, sizeof(text));
    Check(!std::strcmp(text, "-0.05"), "-5 reads -0.05");
    wchar_t wide[16]{};
    CentiText(-79, wide, std::size(wide));
    Check(!std::wcscmp(wide, L"-0.79"), "-79 reads -0.79 in a wide string");
}

void Values()
{
    // The menu's modes on a 3840x2160 window (live_policy::DlssModeSize).
    Check(RatioCenti(2560, 3840) == -58, "Quality (2/3) is -0.58");
    Check(RatioCenti(2227, 3840) == -79, "Balanced (0.58) is -0.79");
    Check(RatioCenti(1920, 3840) == -100, "Performance (1/2) is -1.00");
    Check(RatioCenti(1280, 3840) == -158, "Ultra Performance (1/3) is -1.58");
    Check(RatioCenti(3840, 3840) == 0 && RatioCenti(4000, 3840) == 0, "no ratio at or above the output size");
    Check(RatioCenti(0, 3840) == 0 && RatioCenti(1920, 0) == 0, "no ratio without both sizes");
    // The same at 2560x1440 rounds the same.
    Check(RatioCenti(1707, 2560) == -58, "Quality at 1440p is -0.58");

    Decision d = Decide(Upscaling(2560, 1440, 3840, 2160));
    Check(d.why == Why::eApplied && d.centi == -58, "auto at Quality: -0.58");
    d = Decide(Upscaling(1920, 1080, 3840, 2160, ParseSetting(L"sharp")));
    Check(d.why == Why::eApplied && d.centi == -200, "sharp at Performance: the guide's -2.0");
    d = Decide(Upscaling(2560, 1440, 3840, 2160, ParseSetting(L"sharp")));
    Check(d.centi == -158, "sharp at Quality: -1.58");
    d = Decide(Upscaling(2560, 1440, 3840, 2160, ParseSetting(L"-0.3")));
    Check(d.why == Why::eApplied && d.centi == -30, "a fixed value is used as it is");
    d = Decide(Upscaling(1280, 720, 3840, 2160, ParseSetting(L"-0.3")));
    Check(d.centi == -30, "a fixed value does not follow the mode");
}

void NotApplied()
{
    Decision d = Decide(Upscaling(2560, 1440, 3840, 2160, ParseSetting(L"off")));
    Check(d.why == Why::eSettingOff && d.centi == 0, "off: nothing");

    Inputs in = Upscaling(2560, 1440, 3840, 2160);
    in.optiScaler = true;
    d = Decide(in);
    Check(d.why == Why::eOptiScaler && d.centi == 0, "OptiScaler's route: its own Mipmap setting");

    in = Upscaling(2560, 1440, 3840, 2160);
    in.gameUpscaler = true;
    d = Decide(in);
    Check(d.why == Why::eGameUpscaler && d.centi == 0, "the game's own upscaler hands the frame over: nothing");

    in = Upscaling(2560, 1440, 3840, 2160);
    in.dlssRunning = false;
    d = Decide(in);
    Check(d.why == Why::eDlssOff && d.centi == 0, "DLSS not running: nothing");

    in = Upscaling(3840, 2160, 3840, 2160);
    in.upscaling = false;   // DLAA
    d = Decide(in);
    Check(d.why == Why::eNotUpscaling && d.centi == 0, "DLAA: nothing");

    in = Upscaling(3840, 2160, 3840, 2160, ParseSetting(L"-1"));
    in.upscaling = false;
    d = Decide(in);
    Check(d.why == Why::eNotUpscaling && d.centi == 0, "DLAA with a fixed value: nothing");

    // A quality named for sizes that are not below the output (a frame caught mid-change) is not upscaling.
    d = Decide(Upscaling(3840, 1440, 3840, 2160));
    Check(d.why == Why::eNotUpscaling, "the full width is not upscaling");
    d = Decide(Upscaling(2560, 2160, 3840, 2160));
    Check(d.why == Why::eNotUpscaling, "the full height is not upscaling");
    d = Decide(Upscaling(0, 0, 3840, 2160));
    Check(d.why == Why::eNotUpscaling, "no render size is not upscaling");

    in = Upscaling(2560, 1440, 3840, 2160);
    in.unreal = true;
    d = Decide(in);
    Check(d.why == Why::eUnreal && d.centi == 0, "Unreal Engine biases its own materials");

    // The order the reasons are given in: the setting first, the route before DLSS's state.
    in = Upscaling(2560, 1440, 3840, 2160, ParseSetting(L"off"));
    in.optiScaler = true;
    in.dlssRunning = false;
    Check(Decide(in).why == Why::eSettingOff, "off is named before the route");
    in.setting = {};
    Check(Decide(in).why == Why::eOptiScaler, "OptiScaler is named before DLSS's state");

    Check(!std::strcmp(WhyName(Why::eApplied), "applied") && !std::strcmp(WhyName(Why::eUnreal), "unreal_engine_bias")
        && !std::strcmp(WhyName(Why::eNotUpscaling), "not_upscaling"), "reasons have log names");
}

void Settling()
{
    Settle settle;
    Check(settle.Taken() == 0, "nothing taken at first");
    for (uint32_t frame = 1; frame < kSettleFrames; ++frame) settle.Update(-58);
    Check(settle.Taken() == 0, "a value is not taken before it held for the settle frames");
    Check(settle.Update(-58) == -58, "a value is taken once it held for the settle frames");

    // One frame without DLSS does not drop it.
    settle.Update(0);
    Check(settle.Update(-58) == -58, "a single frame without it keeps the value");
    for (uint32_t frame = 0; frame < kSettleFrames - 1; ++frame) settle.Update(0);
    Check(settle.Taken() == -58, "still kept one frame short of the settle frames");
    Check(settle.Update(0) == 0, "dropped once off for the settle frames");

    // A value that keeps changing is never taken.
    Settle flicker;
    for (uint32_t frame = 0; frame < 4 * kSettleFrames; ++frame) flicker.Update(frame % 2 ? -58 : -100);
    Check(flicker.Taken() == 0, "a value that changes every frame is not taken");

    // A new value restarts the count.
    Settle change;
    for (uint32_t frame = 0; frame < kSettleFrames; ++frame) change.Update(-58);
    for (uint32_t frame = 0; frame < kSettleFrames - 1; ++frame) change.Update(-100);
    change.Update(-158);
    Check(change.Taken() == -58, "a third value restarts the count");
    for (uint32_t frame = 1; frame < kSettleFrames; ++frame) change.Update(-158);
    Check(change.Taken() == -158, "and is taken after its own settle frames");
    change.Reset();
    Check(change.Taken() == 0, "reset takes it back to nothing");
}

void Samplers()
{
    // Direct3D's filters, by value.
    Check(Classify(Material(0x15)) == Verdict::eBias, "trilinear (MIN_MAG_MIP_LINEAR) wrapping: biased");
    Check(Classify(Material(0x55)) == Verdict::eBias, "anisotropic wrapping: biased");
    Check(Classify(Material(0x54)) == Verdict::eBias, "Direct3D 12 anisotropic with a point mip filter: biased");
    Check(Classify(Material(0x14)) == Verdict::eBias, "bilinear (MIN_MAG_LINEAR_MIP_POINT, Unity's default): biased");
    Check(Classify(Material(0x10)) == Verdict::eBias, "MIN_LINEAR_MAG_MIP_POINT: biased");
    Check(Classify(Material(0x11)) == Verdict::eBias, "MIN_LINEAR_MAG_POINT_MIP_LINEAR: biased");
    Check(Classify(Material(0x00)) == Verdict::ePoint, "MIN_MAG_MIP_POINT: left alone");
    Check(Classify(Material(0x01)) == Verdict::ePoint, "MIN_MAG_POINT_MIP_LINEAR: left alone");
    Check(Classify(Material(0x05)) == Verdict::ePoint, "MIN_POINT_MAG_MIP_LINEAR: left alone");
    Check(Classify(Material(0x95)) == Verdict::eComparison, "COMPARISON_MIN_MAG_MIP_LINEAR (a shadow map's): left alone");
    Check(Classify(Material(0xd5)) == Verdict::eComparison, "COMPARISON_ANISOTROPIC: left alone");
    Check(Classify(Material(0x115)) == Verdict::eMinMax, "MINIMUM_MIN_MAG_MIP_LINEAR: left alone");
    Check(Classify(Material(0x195)) == Verdict::eMinMax, "MAXIMUM_MIN_MAG_MIP_LINEAR: left alone");
    Check(Classify(Material(0x155)) == Verdict::eMinMax, "MINIMUM_ANISOTROPIC: left alone");

    // Shapes the file does not know: fail closed.
    Check(Classify(Material(0x215)) == Verdict::eUnknown, "an unknown filter bit: left alone");
    Check(Classify(Material(0x80000015u)) == Verdict::eUnknown, "a high filter bit: left alone");
    Check(Classify(Material(0x41)) == Verdict::eUnknown, "anisotropic without linear min and mag: left alone");
    Sampler s = Material();
    s.addressU = 0;
    Check(Classify(s) == Verdict::eUnknown, "address mode 0: left alone");
    s = Material();
    s.addressW = 6;
    Check(Classify(s) == Verdict::eUnknown, "address mode 6: left alone");
    s = Material();
    s.flags = 0x4;
    Check(Classify(s) == Verdict::eUnknown, "an unknown Direct3D 12 sampler flag: left alone");
    s = Material();
    s.mipLodBias = std::nanf("");
    Check(Classify(s) == Verdict::eUnknown, "a NaN bias: left alone");
    s = Material();
    s.mipLodBias = std::numeric_limits<float>::infinity();
    Check(Classify(s) == Verdict::eUnknown, "an infinite bias: left alone");
    s = Material();
    s.maxLod = std::nanf("");
    Check(Classify(s) == Verdict::eUnknown, "a NaN MaxLOD: left alone");

    // Direct3D 12's flags.
    s = Material();
    s.flags = kFlagUintBorder;
    Check(Classify(s) == Verdict::eBias, "a uint border colour: biased");
    s = Material();
    s.flags = kFlagUnnormalized;
    Check(Classify(s) == Verdict::eUnnormalized, "unnormalized coordinates: left alone");

    // Mips to choose from.
    s = Material();
    s.maxLod = 0.0f;
    Check(Classify(s) == Verdict::eNoMips, "MaxLOD 0: left alone");
    s = Material();
    s.minLod = 2.0f;
    s.maxLod = 2.0f;
    Check(Classify(s) == Verdict::eNoMips, "a fixed level: left alone");
    s = Material();
    s.minLod = 3.0f;
    s.maxLod = 1.0f;
    Check(Classify(s) == Verdict::eNoMips, "MaxLOD below MinLOD: left alone");
    s = Material();
    s.maxLod = std::numeric_limits<float>::infinity();
    Check(Classify(s) == Verdict::eBias, "an infinite MaxLOD: biased");

    // Addressing: a pass's samplers clamp; a material's repeat.
    s = Material();
    s.addressU = s.addressV = s.addressW = kAddressClamp;
    Check(Classify(s) == Verdict::eClamped, "clamped (a post-process pass's): left alone");
    s.addressU = s.addressV = kAddressBorder;
    Check(Classify(s) == Verdict::eClamped, "border: left alone");
    s.addressU = kAddressWrap;
    Check(Classify(s) == Verdict::eBias, "wrapping on U alone: biased");
    s.addressU = kAddressClamp;
    s.addressV = kAddressMirror;
    Check(Classify(s) == Verdict::eBias, "mirroring on V alone: biased");
    s.addressV = kAddressMirrorOnce;
    Check(Classify(s) == Verdict::eBias, "mirror once on V: biased");
    s.addressU = s.addressV = kAddressClamp;
    s.addressW = kAddressWrap;
    Check(Classify(s) == Verdict::eClamped, "wrapping on W alone (a volume's depth): left alone");

    // The order the reasons are given in: an unknown shape first, then comparison before point.
    s = Material(0x80);   // COMPARISON_MIN_MAG_MIP_POINT
    Check(Classify(s) == Verdict::eComparison, "a point comparison sampler is a comparison sampler");
    s.addressU = 9;
    Check(Classify(s) == Verdict::eUnknown, "an unknown address mode is named before comparison");

    Check(!std::strcmp(VerdictName(Verdict::eBias), "biased") && !std::strcmp(VerdictName(Verdict::eClamped), "clamped")
        && !std::strcmp(VerdictName(Verdict::eUnknown), "unknown_shape"), "verdicts have log names");
}

void Bias()
{
    Check(Biased(0.0f, -58) == -0.58f, "no game bias: ours");
    Check(Biased(-0.5f, -58) == -0.5f - 0.58f, "the game's bias is kept and ours added");
    Check(Biased(1.0f, -100) == 0.0f, "a positive game bias is kept too");
    Check(Biased(-15.8f, -100) == kLodBiasMin, "kept to -16");
    Check(Biased(15.99f, 0) == kLodBiasMax && Biased(20.0f, 0) == kLodBiasMax, "kept to 15.99");
}
}

int main()
{
    Settings();
    Values();
    NotApplied();
    Settling();
    Samplers();
    Bias();
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
