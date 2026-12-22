// SceneFeed live: the decisions that need no graphics API (source/native/scene_feed/live_policy.h).
// Built /W4 /WX, C++20, with source/native on the include path; no D3D. Exit code 0 when everything passed.
#include "scene_feed/live_policy.h"
#include "scene_feed/fullscreen_policy.h"
#include "scene_feed/fromsoft_policy.h"
#include <algorithm>
#include "scene_feed/camera_matrix.h"
#include <cmath>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

using namespace scene_feed::live_policy;

namespace
{
int gFailures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); ++gFailures; } } while (false)

bool Close(double a, double b, double tolerance = 1e-3) { return std::fabs(a - b) <= tolerance; }
bool Same(const char* a, const char* b) { return std::strcmp(a, b) == 0; }

void TestSettings()
{
    CHECK(ParseGenerator(nullptr) == Generator::eAuto);
    CHECK(ParseGenerator(L"") == Generator::eAuto);
    CHECK(ParseGenerator(L"auto") == Generator::eAuto);
    CHECK(ParseGenerator(L"fsr") == Generator::eAuto);
    CHECK(ParseGenerator(L"dlssg") == Generator::eDlssg);
    CHECK(ParseGenerator(L"DLSS-G") == Generator::eDlssg);
    CHECK(ParseGenerator(L"Dlss") == Generator::eDlssg);
    CHECK(ParseGenerator(L"xemfg") == Generator::eXemfg);
    CHECK(ParseGenerator(L"XeFG") == Generator::eXemfg);
    CHECK(ParseGenerator(L"xess") == Generator::eXemfg);

    CHECK(ParseMotion(nullptr) == MotionMode::eAuto);
    CHECK(ParseMotion(L"auto") == MotionMode::eAuto);
    CHECK(ParseMotion(L"velocity") == MotionMode::eAuto);
    CHECK(ParseMotion(L"zero") == MotionMode::eZero);
    CHECK(ParseMotion(L"ZERO") == MotionMode::eZero);
    CHECK(ParseMotion(L"Proven") == MotionMode::eProven);

    CHECK(ParseDepth(nullptr) == DepthMode::eScene);
    CHECK(ParseDepth(L"scene") == DepthMode::eScene);
    CHECK(ParseDepth(L"") == DepthMode::eScene);
    CHECK(ParseDepth(L"blank") == DepthMode::eBlank);
    CHECK(ParseDepth(L"BLANK") == DepthMode::eBlank);

    CHECK(ParseFlip(nullptr) == Flip::eAuto && ParseFlip(L"") == Flip::eAuto && ParseFlip(L"auto") == Flip::eAuto);
    CHECK(ParseFlip(L"on") == Flip::eOn && ParseFlip(L"1") == Flip::eOn && ParseFlip(L"Flipped") == Flip::eOn);
    CHECK(ParseFlip(L"off") == Flip::eOff && ParseFlip(L"0") == Flip::eOff && ParseFlip(L"UPRIGHT") == Flip::eOff);
    CHECK(Same(FlipName(Flip::eAuto), "auto") && Same(FlipName(Flip::eOn), "on") && Same(FlipName(Flip::eOff), "off"));

    const Settings defaults;
    CHECK(defaults.flip == Flip::eAuto);
    CHECK(defaults.enabled && defaults.generator == Generator::eAuto && defaults.motion == MotionMode::eAuto);
    CHECK(defaults.depth == DepthMode::eScene && defaults.bridgeD3D11 && defaults.takeD3D12 && !defaults.force && defaults.trace);
}

SeatChoice Choose(Generator wanted, bool dlssgReady, bool xemfgReady)
{
    SeatInputs in;
    in.wanted = wanted;
    in.dlssgReady = dlssgReady;
    in.xemfgReady = xemfgReady;
    return ChooseSeat(in);
}

void TestSeats()
{
    // The six reasons.
    SeatChoice choice = Choose(Generator::eAuto, true, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    choice = Choose(Generator::eDlssg, true, false);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    choice = Choose(Generator::eXemfg, true, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    choice = Choose(Generator::eXemfg, false, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    choice = Choose(Generator::eDlssg, false, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "dlssg_unavailable"));
    choice = Choose(Generator::eAuto, false, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "dlssg_unavailable_auto"));
    choice = Choose(Generator::eXemfg, true, false);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_unavailable"));
    for (const Generator wanted : {Generator::eAuto, Generator::eDlssg, Generator::eXemfg})
    {
        choice = Choose(wanted, false, false);
        CHECK(choice.seat == Seat::eNone && Same(choice.why, "no_generator"));
    }
    const SeatChoice none;
    CHECK(none.seat == Seat::eNone && Same(none.why, ""));

    CHECK(Same(SeatName(Seat::eNone), "none"));
    CHECK(Same(SeatName(Seat::eXemfg), "xemfg"));
    CHECK(Same(SeatName(Seat::eDlssg), "dlssg"));
}

SeatChoice ChooseBehind(Generator wanted, bool dlssgReady, bool xemfgReady, bool behind)
{
    SeatInputs in;
    in.wanted = wanted;
    in.dlssgReady = dlssgReady;
    in.xemfgReady = xemfgReady;
    in.xemfgBehindDlssg = behind;
    return ChooseSeat(in);
}

// xemfgseat.1: XeMFG behind the DLSS-G seat's Streamline.
void TestSeatsBehindStreamline()
{
    CHECK(!SeatInputs{}.xemfgBehindDlssg);
    // The switch on and XeFG prepared behind the private Streamline: the DLSS-G seat, with XeFG as its generator.
    SeatChoice choice = ChooseBehind(Generator::eXemfg, true, true, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_behind_streamline"));
    // XeFG's route needs the private Streamline: without it, the XeMFG host's own chain as before.
    choice = ChooseBehind(Generator::eXemfg, false, true, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    // Prepared or not, the route is only for XeMFG wanted: DLSS-G asked for (or auto with the switch off) stays DLSS-G.
    choice = ChooseBehind(Generator::eAuto, true, true, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    choice = ChooseBehind(Generator::eDlssg, true, false, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    // Not prepared (a refused provider, an unknown GPU family): the takeover, as before xemfgseat.1.
    choice = ChooseBehind(Generator::eXemfg, true, true, false);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    choice = ChooseBehind(Generator::eXemfg, true, false, false);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_unavailable"));
    // Behind Streamline the generator is XeFG's provider, which loads the pair itself.
    choice = ChooseBehind(Generator::eXemfg, true, false, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_behind_streamline"));
    choice = ChooseBehind(Generator::eXemfg, false, false, true);
    CHECK(choice.seat == Seat::eNone && Same(choice.why, "no_generator"));
}

// xemfgseat.1: exclusive fullscreen emulated for the XeMFG host's chain (scene_feed/fullscreen_policy.h).
void TestFullscreenEmulation()
{
    namespace fp = scene_feed::fullscreen_policy;
    CHECK(Settings{}.emulateFullscreen);
    // Only a SceneFeed chain on the XeMFG seat that the XeMFG host made, and only with the setting.
    CHECK(fp::Emulate(true, true, true));
    CHECK(!fp::Emulate(false, true, true));
    CHECK(!fp::Emulate(true, false, true));
    CHECK(!fp::Emulate(true, true, false));

    // A chain asked for in fullscreen is created windowed and starts in emulated fullscreen.
    fp::Creation creation = fp::AtCreation(true, false);
    CHECK(creation.windowed && creation.startFullscreen);
    creation = fp::AtCreation(true, true);
    CHECK(creation.windowed && !creation.startFullscreen);
    creation = fp::AtCreation(false, false);
    CHECK(!creation.windowed && !creation.startFullscreen);
    creation = fp::AtCreation(false, true);
    CHECK(creation.windowed && !creation.startFullscreen);

    // WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPSIBLINGS with WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_APPWINDOW.
    constexpr uint32_t kOverlappedWindow = 0x00CF0000u, kVisible = 0x10000000u, kClipSiblings = 0x04000000u;
    constexpr uint32_t kExAppWindow = 0x00040000u;
    const fp::Style windowed{kOverlappedWindow | kVisible | kClipSiblings, fp::kExWindowEdge | fp::kExClientEdge | kExAppWindow};
    const fp::Style borderless = fp::Borderless(windowed);
    CHECK(borderless.style == (fp::kPopup | kVisible | kClipSiblings));
    CHECK(borderless.exStyle == kExAppWindow);
    CHECK(fp::Borderless(borderless) == borderless);   // already borderless: unchanged
    // Maximized or minimized windows come out as plain popups.
    CHECK(fp::Borderless({kOverlappedWindow | kVisible | fp::kMaximize, 0}).style == (fp::kPopup | kVisible));
    CHECK(fp::Borderless({fp::kPopup | kVisible | fp::kMinimize, 0}).style == (fp::kPopup | kVisible));
    CHECK(fp::Placeable(windowed.style) && fp::Placeable(borderless.style));
    CHECK(!fp::Placeable(fp::kChild | kVisible));

    // A 4K display at the desktop's origin, and one to its left.
    const fp::Rect display{0, 0, 3840, 2160};
    const fp::Rect left{-2560, 0, 0, 1440};
    fp::Placement placement = fp::Place(borderless, display, display);
    CHECK(!placement.restyle && !placement.move);   // Elden Ring's popup at the display's size: nothing to change
    placement = fp::Place(windowed, {100, 100, 1380, 820}, display);
    CHECK(placement.restyle && placement.move);
    placement = fp::Place(borderless, {0, 0, 3840, 2159}, display);
    CHECK(!placement.restyle && placement.move);
    placement = fp::Place(windowed, display, display);
    CHECK(placement.restyle && !placement.move);
    placement = fp::Place(borderless, display, left);
    CHECK(!placement.restyle && placement.move);

    // What the game is told.
    CHECK(!fp::ReportedWindowed(true, true, true));    // emulated fullscreen on a windowed chain: fullscreen
    CHECK(fp::ReportedWindowed(true, false, true));    // emulated, windowed: windowed
    CHECK(fp::ReportedWindowed(true, false, false));   // emulated, windowed, whatever the chain says
    CHECK(fp::ReportedWindowed(false, true, true));    // not emulated: the chain's own
    CHECK(!fp::ReportedWindowed(false, false, false));

    // Tearing: with the emulation, where the system supports it, for a window that is not a child.
    CHECK(fp::Tearing(true, true, kOverlappedWindow | kVisible));
    CHECK(fp::Tearing(true, true, fp::kPopup | kVisible));
    CHECK(!fp::Tearing(false, true, fp::kPopup | kVisible));
    CHECK(!fp::Tearing(true, false, fp::kPopup | kVisible));
    CHECK(!fp::Tearing(true, true, fp::kChild | kVisible));
    // Elden Ring's chain: ALLOW_MODE_SWITCH | FRAME_LATENCY_WAITABLE_OBJECT (0x42), and every resize after.
    CHECK(fp::ChainFlags(true, 0x42u) == 0x842u);
    CHECK(fp::ChainFlags(true, 0x842u) == 0x842u);
    CHECK(fp::ChainFlags(true, 0u) == fp::kChainAllowTearing);
    CHECK(fp::ChainFlags(false, 0x42u) == 0x42u);
    // Presents tear at interval 0 only (the menu's V-Sync Off, or the game's own), never a test Present.
    CHECK(fp::PresentFlags(true, 0, 0) == fp::kPresentAllowTearing);
    CHECK(fp::PresentFlags(true, 0, fp::kPresentAllowTearing) == fp::kPresentAllowTearing);
    CHECK(fp::PresentFlags(true, 1, 0) == 0u);
    CHECK(fp::PresentFlags(true, 0, fp::kPresentTest) == fp::kPresentTest);
    CHECK(fp::PresentFlags(false, 0, 0) == 0u);
}

void TestFormats()
{
    struct Family
    {
        DXGI_FORMAT format, copy, read;
    };
    static constexpr Family kFamilies[] = {
        {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT},
        {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT},
        {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
        {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
        {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
        {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
        {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
        {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
        {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM},
        {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM},
    };
    for (const Family& family : kFamilies)
    {
        CHECK(DepthFormat(family.format));
        CHECK(DepthCopyFormat(family.format) == family.copy);
        CHECK(DepthReadFormat(family.format) == family.read);
        // A copy's own format is a depth format of the same family again.
        CHECK(DepthFormat(family.copy) && DepthCopyFormat(family.copy) == family.copy && DepthReadFormat(family.copy) == family.read);
    }
    // Colour formats, the stencil planes and the plain one-channel formats are no depth targets.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_FLOAT,
             DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT,
             DXGI_FORMAT_X24_TYPELESS_G8_UINT, DXGI_FORMAT_R32G32_FLOAT})
    {
        CHECK(!DepthFormat(format));
        CHECK(DepthCopyFormat(format) == DXGI_FORMAT_UNKNOWN);
        CHECK(DepthReadFormat(format) == DXGI_FORMAT_UNKNOWN);
    }

    CHECK(VelocityRank(DXGI_FORMAT_R16G16_FLOAT) == 6u);
    CHECK(VelocityRank(DXGI_FORMAT_R16G16_UNORM) == 6u);
    CHECK(VelocityRank(DXGI_FORMAT_R16G16_SNORM) == 5u);
    CHECK(VelocityRank(DXGI_FORMAT_R32G32_FLOAT) == 4u);
    CHECK(VelocityRank(DXGI_FORMAT_R16G16B16A16_UNORM) == 3u);
    CHECK(VelocityRank(DXGI_FORMAT_R8G8_UNORM) == 2u);
    CHECK(VelocityRank(DXGI_FORMAT_R8G8_SNORM) == 2u);
    // Scene colour, integer and typeless formats are no candidates.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
             DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UINT,
             DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_D32_FLOAT})
        CHECK(VelocityRank(format) == 0u);

    CHECK(UnormVelocity(DXGI_FORMAT_R16G16_UNORM));
    CHECK(UnormVelocity(DXGI_FORMAT_R16G16B16A16_UNORM));
    CHECK(UnormVelocity(DXGI_FORMAT_R8G8_UNORM));
    CHECK(!UnormVelocity(DXGI_FORMAT_R16G16_FLOAT));
    CHECK(!UnormVelocity(DXGI_FORMAT_R16G16_SNORM));
    CHECK(!UnormVelocity(DXGI_FORMAT_R8G8_SNORM));
    CHECK(!UnormVelocity(DXGI_FORMAT_R32G32_FLOAT));
    CHECK(!UnormVelocity(DXGI_FORMAT_R8G8B8A8_UNORM));
}

void TestSceneSized()
{
    CHECK(SceneSized(1920, 1080, 1920, 1080));
    CHECK(SceneSized(1280, 720, 1920, 1080));      // a render scale below the output
    CHECK(SceneSized(2560, 1440, 1920, 1080));     // supersampling
    // A quarter to twice the output's width, both ends included.
    CHECK(SceneSized(960, 540, 3840, 2160));
    CHECK(!SceneSized(952, 536, 3840, 2160));
    CHECK(SceneSized(3840, 2160, 1920, 1080));
    CHECK(!SceneSized(3856, 2168, 1920, 1080));
    // The output's shape within 3 %: 16:9 is 1.7778, so 1.83 passes and 1.84 does not; nor do 1.72 and below.
    CHECK(SceneSized(1830, 1000, 1920, 1080));
    CHECK(!SceneSized(1840, 1000, 1920, 1080));
    CHECK(SceneSized(1730, 1000, 1920, 1080));
    CHECK(!SceneSized(1720, 1000, 1920, 1080));
    // Shadow maps, cube faces, atlases, another monitor's shape.
    CHECK(!SceneSized(2048, 2048, 1920, 1080));
    CHECK(!SceneSized(1024, 1024, 1920, 1080));
    CHECK(!SceneSized(4096, 1024, 1920, 1080));
    CHECK(!SceneSized(1920, 1200, 1920, 1080));
    CHECK(!SceneSized(1920, 1080, 2560, 1080));
    CHECK(SceneSized(2560, 1080, 3440, 1440));
    // Nothing without a size.
    CHECK(!SceneSized(0, 1080, 1920, 1080));
    CHECK(!SceneSized(1920, 0, 1920, 1080));
    CHECK(!SceneSized(1920, 1080, 0, 1080));
    CHECK(!SceneSized(1920, 1080, 1920, 0));
}

void TestDepthPicker()
{
    constexpr uint64_t kA = 0x1000, kB = 0x2000, kC = 0x3000;
    DepthPicker picker;
    CHECK(picker.Main() == 0u && picker.Switches() == 0u);
    CHECK(picker.Update(nullptr, 0) == 0u);

    // A menu: nothing draws enough to be a scene.
    const DepthUse menu[] = {{kA, kMinSceneDraws - 1}, {kB, 3}};
    CHECK(picker.Update(menu, 2) == 0u);
    CHECK(picker.Switches() == 0u);

    // The busiest target is the scene's at once.
    const DepthUse scene[] = {{kB, 20}, {kA, 300}, {kC, 40}};
    CHECK(picker.Update(scene, 3) == kA);
    CHECK(picker.Main() == kA && picker.Switches() == 1u);
    // It stays through a menu while it is still drawn to.
    CHECK(picker.Update(menu, 2) == kA);

    // Another target has to be the busiest kDepthSwitchFrames frames in a row.
    const DepthUse challenged[] = {{kA, 100}, {kB, 500}};
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(challenged, 2) == kA);
    CHECK(picker.Update(scene, 3) == kA);          // one frame of the old order: the count starts again
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(challenged, 2) == kA);
    CHECK(picker.Update(challenged, 2) == kB);
    CHECK(picker.Main() == kB && picker.Switches() == 2u);

    // A different challenger starts a count of its own.
    const DepthUse other[] = {{kB, 100}, {kC, 500}};
    const DepthUse another[] = {{kB, 100}, {kA, 500}};
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(other, 2) == kB);
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(another, 2) == kB);
    CHECK(picker.Update(another, 2) == kA);
    CHECK(picker.Switches() == 3u);

    // The scene's target going unused lets the busiest take over after kDepthVanishFrames frames.
    const DepthUse moved[] = {{kC, 200}};
    for (uint32_t frame = 1; frame < kDepthVanishFrames; ++frame)
        CHECK(picker.Update(moved, 1) == kA);
    CHECK(picker.Update(moved, 1) == kC);
    CHECK(picker.Switches() == 4u);

    // Unused with nothing to replace it (a loading screen): it stays, and the next scene's target takes over at once.
    for (int frame = 0; frame < 10; ++frame)
        CHECK(picker.Update(nullptr, 0) == kC);
    const DepthUse fresh[] = {{kA, 300}};
    CHECK(picker.Update(fresh, 1) == kA);
    CHECK(picker.Switches() == 5u);

    // globalfix.1: the scene left its target for another and a few things are still drawn into the old one (State of
    // Decay 2): under kDepthDesertedDraws and half the busiest's counts as unused, so the busiest takes over after
    // kDepthVanishFrames. A target still drawing a scene's share waits the full kDepthSwitchFrames (above).
    {
        DepthPicker left;
        const DepthUse before[] = {{kA, 300}, {kB, 20}};
        CHECK(left.Update(before, 2) == kA);
        const DepthUse after[] = {{kA, kDepthDesertedDraws - 11}, {kB, 33}};
        for (uint32_t frame = 1; frame < kDepthVanishFrames; ++frame)
            CHECK(left.Update(after, 2) == kA);
        CHECK(left.Update(after, 2) == kB);
        CHECK(left.Switches() == 2u);
        // And back the same way when the game moves its scene again.
        const DepthUse back[] = {{kA, 31}, {kB, 4}};
        for (uint32_t frame = 1; frame < kDepthVanishFrames; ++frame)
            CHECK(left.Update(back, 2) == kB);
        CHECK(left.Update(back, 2) == kA);
        // Not deserted: kDepthDesertedDraws or more, or at least half the busiest's.
        const DepthUse busy[] = {{kA, kDepthDesertedDraws}, {kB, 500}};
        const DepthUse half[] = {{kA, 20}, {kB, 40}};
        for (uint32_t frame = 0; frame < 2 * kDepthVanishFrames; ++frame) {
            CHECK(left.Update(frame % 2 ? busy : half, 2) == kA);
        }
        // A frame where no target draws a scene's worth does not count either way.
        DepthPicker quiet;
        CHECK(quiet.Update(before, 2) == kA);
        const DepthUse dim[] = {{kA, 2}, {kB, kMinSceneDraws - 1}};
        for (uint32_t frame = 0; frame < 2 * kDepthVanishFrames; ++frame)
            CHECK(quiet.Update(dim, 2) == kA);
    }

    // A destroyed texture is forgotten: the next frame's busiest is taken without a wait.
    picker.Forget(kA);
    CHECK(picker.Main() == 0u);
    CHECK(picker.Update(challenged, 2) == kB);
    CHECK(picker.Switches() == 6u);
    // Forgetting the challenger drops its count.
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(other, 2) == kB);
    picker.Forget(kC);
    CHECK(picker.Update(other, 2) == kB);
    CHECK(picker.Switches() == 6u);
    picker.Forget(0x9999);                         // unknown: nothing happens
    CHECK(picker.Main() == kB);
}

void TestDepthDirection()
{
    DepthDirection direction;
    CHECK(!direction.known && !direction.reversed);
    direction.Cleared(0.5f);                       // says nothing about near and far
    CHECK(!direction.known);
    direction.Cleared(0.0f);
    CHECK(direction.known && direction.reversed);
    direction.Cleared(0.25f);                      // keeps what is known
    CHECK(direction.known && direction.reversed);
    direction.Cleared(1.0f);
    CHECK(direction.known && !direction.reversed);
    direction.Cleared(-1.0f);
    CHECK(direction.known && direction.reversed);
    direction.Cleared(2.0f);
    CHECK(direction.known && !direction.reversed);
}

void TestSegmentCapture()
{
    SegmentCapture capture;
    CHECK(!capture.Captured() && capture.CapturedDraws() == 0u && capture.Threshold() == 0u && capture.Copies() == 0u);
    // A segment without draws is never copied, not even as the frame's last chance.
    CHECK(!capture.EndSegment());
    CHECK(!capture.EndSegment(true));

    // Greedy while nothing is learned: every segment that beats the frame's best so far.
    capture.Draw(5);
    CHECK(capture.Pending() == 5u);
    CHECK(capture.EndSegment());
    CHECK(capture.Pending() == 0u);
    capture.Draw(3);
    CHECK(!capture.EndSegment());                  // fewer than the copy already taken
    capture.Draw(19);
    capture.Draw();
    CHECK(capture.Pending() == 20u);
    CHECK(capture.EndSegment());
    capture.Draw(20);
    CHECK(!capture.EndSegment());                  // as many is not more
    capture.Draw(2);
    CHECK(!capture.EndSegment(true));              // the last chance is for a frame without a copy
    CHECK(capture.Captured() && capture.CapturedDraws() == 20u && capture.Copies() == 2u);
    capture.EndFrame();
    CHECK(!capture.Captured() && capture.Threshold() == 8u);     // 40 % of 20

    // Learned: one copy a frame in a steady scene.
    capture.Draw(5);
    CHECK(!capture.EndSegment());                  // under the threshold
    capture.Draw(3);
    CHECK(!capture.EndSegment());
    capture.Draw(20);
    CHECK(capture.EndSegment());
    capture.Draw(2);
    CHECK(!capture.EndSegment(true));
    CHECK(capture.Copies() == 3u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 8u);

    // A segment that reaches the threshold is copied, and a busier one later in the frame replaces it.
    capture.Draw(8);
    CHECK(capture.EndSegment());
    capture.Draw(30);
    CHECK(capture.EndSegment());
    CHECK(capture.CapturedDraws() == 30u && capture.Copies() == 5u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 12u);

    // The scene got lighter: nothing reaches the threshold, and the frame's last segment is taken as it is.
    capture.Draw(5);
    CHECK(!capture.EndSegment());
    capture.Draw(7);
    CHECK(capture.EndSegment(true));
    CHECK(capture.Captured() && capture.CapturedDraws() == 7u && capture.Copies() == 6u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 2u);              // 40 % of 7, rounded down

    // Frames without a copy halve what is expected; a copy in between starts that count again; after four such
    // frames in a row the next scene is learned greedily from nothing.
    capture.Draw(320);
    CHECK(capture.EndSegment());
    capture.EndFrame();
    CHECK(capture.Threshold() == 128u);
    capture.Draw(100);
    CHECK(!capture.EndSegment());
    capture.EndFrame();
    CHECK(capture.Threshold() == 64u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 32u);
    capture.Draw(40);
    CHECK(capture.EndSegment());
    capture.EndFrame();
    CHECK(capture.Threshold() == 16u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 8u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 4u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 2u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 0u);
    capture.Draw();
    CHECK(capture.EndSegment());

    // EndFrame drops draws of a segment that never ended; Reset forgets what was learned and keeps the count of copies.
    capture.EndFrame();
    capture.Draw(50);
    capture.EndFrame();
    CHECK(capture.Pending() == 0u);
    const uint64_t copies = capture.Copies();
    capture.Draw(9);
    capture.Reset();
    CHECK(capture.Pending() == 0u && capture.Threshold() == 0u && !capture.Captured() && capture.Copies() == copies);

    // A minimum number of draws holds even for the last chance; a minimum of 0 means 1.
    SegmentCapture strict(3);
    strict.Draw(2);
    CHECK(!strict.EndSegment(true));
    strict.Draw(3);
    CHECK(strict.EndSegment(true));
    SegmentCapture lenient(0);
    CHECK(!lenient.EndSegment(true));
    SegmentCapture alternating(kMinSceneDraws);
    for (unsigned i = 0; i < 30; ++i) {
        const unsigned draws = i % 2 ? 48u : 640u;
        alternating.Draw(draws);
        CHECK(alternating.EndSegment() == (i != 1));
        CHECK(alternating.CapturedDraws() == (i != 1 ? draws : 0u));
        alternating.EndFrame();
    }
    for (unsigned i = 0; i < 10; ++i) {
        alternating.Draw(640);
        CHECK(alternating.EndSegment());
        alternating.EndFrame();
    }
    CHECK(alternating.Threshold() == 256);
    alternating.Reset();
    alternating.Draw(kMinSceneDraws-1);
    CHECK(!alternating.EndSegment(true) && !alternating.Threshold());
    lenient.Draw();
    CHECK(lenient.EndSegment());
}

bool SameHypothesis(const Hypothesis& a, const Hypothesis& b)
{
    return a.bias == b.bias && a.units == b.units && a.signX == b.signX && a.signY == b.signY && a.flipped == b.flipped;
}

void TestHypotheses()
{
    static_assert(kMaxHypotheses == 32);
    Hypothesis list[kMaxHypotheses];

    // Float and signed formats: three units, four sign pairs; then the same twelve with the rows mirrored.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R8G8_SNORM})
    {
        CHECK(BuildHypotheses(format, list) == 24u);
        for (uint32_t index = 0; index < 24; ++index)
        {
            const uint32_t place = index % 12;
            CHECK(list[index].bias == Bias::eNone);
            CHECK(list[index].units == (place < 4 ? Units::eUv : place < 8 ? Units::eNdc : Units::ePixels));
            CHECK(list[index].flipped == (index >= 12));
            CHECK(list[index].signX == list[place].signX && list[index].signY == list[place].signY);
            for (uint32_t earlier = 0; earlier < index; ++earlier)
                CHECK(!SameHypothesis(list[earlier], list[index]));
        }
    }

    // The readings that take the texture the other way up, with the same units and X sign: one for each Y sign.
    uint32_t partners[2]{99, 99};
    CHECK(FlipPartners(list, 24, 3, partners) == 2u && partners[0] == 13u && partners[1] == 15u);    // of plain/uv/x-/y+
    CHECK(FlipPartners(list, 24, 15, partners) == 2u && partners[0] == 1u && partners[1] == 3u);     // and back
    CHECK(FlipPartners(list, 24, 8, partners) == 2u && partners[0] == 20u && partners[1] == 22u);    // of plain/pixels/x+/y+
    CHECK(FlipPartners(list, 12, 3, partners) == 0u);     // a set without mirrored readings
    CHECK(FlipPartners(list, 24, 24, partners) == 0u);
    CHECK(FlipPartners(nullptr, 24, 3, partners) == 0u);
    CHECK(list[0].signX == 1 && list[0].signY == 1);
    CHECK(list[1].signX == -1 && list[1].signY == -1);
    CHECK(list[2].signX == 1 && list[2].signY == -1);
    CHECK(list[3].signX == -1 && list[3].signY == 1);
    CHECK(list[7].signX == -1 && list[7].signY == 1);

    // Unsigned formats: Unreal's encoding first, then the centred reading in three units.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R8G8_UNORM})
    {
        CHECK(BuildHypotheses(format, list) == 32u);
        for (uint32_t index = 0; index < 32; ++index)
        {
            const uint32_t place = index % 16;
            CHECK(list[index].bias == (place < 4 ? Bias::eUnreal : Bias::eHalf));
            CHECK(list[index].units == (place < 4 || (place >= 8 && place < 12) ? Units::eNdc : place < 8 ? Units::eUv : Units::ePixels));
            CHECK(list[index].flipped == (index >= 16));
            for (uint32_t earlier = 0; earlier < index; ++earlier)
                CHECK(!SameHypothesis(list[earlier], list[index]));
        }
    }

    // No candidate, no hypotheses.
    CHECK(BuildHypotheses(DXGI_FORMAT_R16G16B16A16_FLOAT, list) == 0u);
    CHECK(BuildHypotheses(DXGI_FORMAT_R8G8B8A8_UNORM, list) == 0u);
    CHECK(BuildHypotheses(DXGI_FORMAT_UNKNOWN, list) == 0u);

    char text[32]{};
    DescribeHypothesis(Hypothesis{Bias::eNone, Units::eUv, 1, 1}, text, sizeof(text));
    CHECK(Same(text, "plain/uv/x+/y+"));
    DescribeHypothesis(Hypothesis{Bias::eUnreal, Units::eNdc, -1, 1}, text, sizeof(text));
    CHECK(Same(text, "unreal/ndc/x-/y+"));
    DescribeHypothesis(Hypothesis{Bias::eHalf, Units::ePixels, 1, -1}, text, sizeof(text));
    CHECK(Same(text, "half/pixels/x+/y-"));
    DescribeHypothesis(Hypothesis{Bias::eNone, Units::eUv, -1, 1, true}, text, sizeof(text));
    CHECK(Same(text, "plain/uv/x-/y+/flip"));
    DescribeHypothesis(Hypothesis{Bias::eUnreal, Units::ePixels, -1, -1, true}, text, sizeof(text));
    CHECK(Same(text, "unreal/pixels/x-/y-/flip"));     // the longest name: it fits the 32 characters the callers give it
    CHECK(DecodeOf(Hypothesis{Bias::eNone, Units::eUv, -1, 1, true}, 1920, 1080).flipped == 1u);
    CHECK(DecodeOf(Hypothesis{Bias::eNone, Units::eUv, -1, 1}, 1920, 1080).flipped == 0u);
    char cut[8]{};
    DescribeHypothesis(Hypothesis{Bias::eHalf, Units::ePixels, 1, -1}, cut, sizeof(cut));
    CHECK(Same(cut, "half/pi"));
}

void TestDecode()
{
    float x = 7.0f, y = 7.0f;

    // Float values in uv: 1 is the whole screen.
    Decode decode = DecodeOf(Hypothesis{Bias::eNone, Units::eUv, 1, 1}, 1920, 1080);
    CHECK(decode.biasX == 0.0f && decode.biasY == 0.0f && decode.scaleX == 1920.0f && decode.scaleY == 1080.0f && decode.marker == 0u);
    DecodeValue(decode, 0.01f, -0.02f, x, y);
    CHECK(Close(x, 19.2) && Close(y, -21.6));
    DecodeValue(decode, 0.0f, 0.5f, x, y);         // no marker: a stored x of 0 is a value like any other
    CHECK(x == 0.0f && y == 540.0f);
    // A sign per axis.
    decode = DecodeOf(Hypothesis{Bias::eNone, Units::eUv, -1, 1}, 1920, 1080);
    DecodeValue(decode, 0.01f, -0.02f, x, y);
    CHECK(Close(x, -19.2) && Close(y, -21.6));
    // ndc: 2 is the whole screen.
    decode = DecodeOf(Hypothesis{Bias::eNone, Units::eNdc, 1, -1}, 1920, 1080);
    CHECK(decode.scaleX == 960.0f && decode.scaleY == -540.0f && decode.marker == 0u);
    DecodeValue(decode, 2.0f, 2.0f, x, y);
    CHECK(x == 1920.0f && y == -1080.0f);
    // Pixels: the size plays no part.
    decode = DecodeOf(Hypothesis{Bias::eNone, Units::ePixels, -1, -1}, 1920, 1080);
    CHECK(decode.scaleX == -1.0f && decode.scaleY == -1.0f);
    DecodeValue(decode, 6.0f, -3.0f, x, y);
    CHECK(x == -6.0f && y == 3.0f);

    // Unsigned values centred on one half, spanning -1..1.
    decode = DecodeOf(Hypothesis{Bias::eHalf, Units::eUv, 1, 1}, 1920, 1080);
    CHECK(decode.biasX == 0.5f && decode.biasY == 0.5f && decode.scaleX == 3840.0f && decode.scaleY == 2160.0f && decode.marker == 0u);
    DecodeValue(decode, 0.5f, 0.5f, x, y);
    CHECK(x == 0.0f && y == 0.0f);
    DecodeValue(decode, 1.0f, 0.0f, x, y);
    CHECK(x == 1920.0f && y == -1080.0f);
    decode = DecodeOf(Hypothesis{Bias::eHalf, Units::eNdc, 1, 1}, 1920, 1080);
    DecodeValue(decode, 1.0f, 0.0f, x, y);
    CHECK(x == 960.0f && y == -540.0f);
    decode = DecodeOf(Hypothesis{Bias::eHalf, Units::ePixels, 1, 1}, 1920, 1080);
    DecodeValue(decode, 0.75f, 0.25f, x, y);
    CHECK(x == 0.5f && y == -0.5f);

    // Unreal Engine 4: stored = v * (0.499 * 0.5) + 32767/65535 with v in ndc, and a stored x of 0 is "no data".
    const float centre = 32767.0f / 65535.0f, slope = 0.499f * 0.5f;
    decode = DecodeOf(Hypothesis{Bias::eUnreal, Units::eNdc, 1, 1}, 1920, 1080);
    CHECK(decode.marker == 1u && decode.biasX == centre && decode.biasY == centre);
    DecodeValue(decode, 0.01f * slope + centre, -0.02f * slope + centre, x, y);
    CHECK(Close(x, 9.6, 0.01) && Close(y, -10.8, 0.01));
    DecodeValue(decode, centre, centre, x, y);
    CHECK(x == 0.0f && y == 0.0f);
    DecodeValue(decode, 0.0f, 0.8f, x, y);         // the marker
    CHECK(x == 0.0f && y == 0.0f);
    DecodeValue(decode, 0.8f, 0.0f, x, y);         // only x carries it
    CHECK(x != 0.0f && y != 0.0f);
    // The engine's own direction (this frame minus the last, y up) is the x-/y+ hypothesis of the list.
    decode = DecodeOf(Hypothesis{Bias::eUnreal, Units::eNdc, -1, 1}, 1920, 1080);
    DecodeValue(decode, 0.01f * slope + centre, 0.02f * slope + centre, x, y);
    CHECK(Close(x, -9.6, 0.01) && Close(y, 10.8, 0.01));
    // As 16-bit texels: one step either side of the centre is a few hundredths of a pixel at this size.
    DecodeValue(decode, 32768.0f / 65535.0f, 32766.0f / 65535.0f, x, y);
    CHECK(std::fabs(x) < 0.07f && std::fabs(y) < 0.04f && x < 0.0f && y < 0.0f);
}

// A pair over `samples` points: "nothing moved" costs `stillMean` luma steps a point, hypothesis `right` costs
// `rightRatio` of that and every other one `wrongRatio`.
AuditPair Pair(uint32_t samples, double stillMean, uint32_t right, double rightRatio, double wrongRatio = 1.1)
{
    AuditPair pair;
    pair.samples = samples;
    pair.still = static_cast<uint64_t>(stillMean * samples);
    for (uint32_t index = 0; index < kMaxHypotheses; ++index)
        pair.warped[index] = static_cast<uint64_t>(static_cast<double>(pair.still) * (index == right ? rightRatio : wrongRatio));
    return pair;
}

void TestAuditProves()
{
    Audit audit;
    CHECK(audit.State() == AuditState::eLearning && audit.Pairs() == 0u && audit.Skipped() == 0u && audit.Losses() == 0u);
    CHECK(audit.BestRatio() == 1.0 && audit.NoDataShare() == 0.0);
    // Not started: nothing is counted.
    CHECK(audit.Add(Pair(4000, 10.0, 0, 0.4)) == AuditState::eLearning);
    CHECK(audit.Pairs() == 0u && audit.Skipped() == 0u);

    audit.Start(12);
    AuditPair moving = Pair(4000, 10.0, 7, 0.45);
    moving.noData = 1000;
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(moving) == AuditState::eLearning);
    CHECK(audit.Best() == 7u && audit.Pairs() == kMinAuditPairs - 1);
    CHECK(audit.Add(moving) == AuditState::eProven);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 7u && audit.Pairs() == kMinAuditPairs);
    // 1000 grid points left out beside 4000 compared: a fifth of the grid held nothing.
    CHECK(Close(audit.BestRatio(), 0.45) && Close(audit.NoDataShare(), 0.2));
    CHECK(audit.Skipped() == 0u && audit.Losses() == 0u);

    // The share of "nothing moved" that proves: exactly kProvenRatio does, a little more does not. The other readings
    // cost 0.8, within kDominantMargin of it, so the ratio alone decides (Dominant does not).
    static_assert(kProvenRatio == 0.72);
    AuditPair edge = Pair(4000, 25.0, 3, 1.0, 0.8);
    CHECK(edge.still == 100000u);
    edge.warped[3] = 72000;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(edge);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 3u);
    edge.warped[3] = 72001;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(edge);
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == 3u);

    // Start reads at most kMaxHypotheses sums, and only as many as it was started with.
    audit.Start(kMaxHypotheses + 4);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, kMaxHypotheses - 1, 0.3));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == kMaxHypotheses - 1);
    audit.Start(4);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 9, 0.1, 1.0));
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == 0u && audit.BestRatio() == 1.0);

    // Dominant: over the ratio, but the cheapest in every pair, under kDominantRatio, and every other reading at least
    // kDominantMargin times as dear (Subnautica, 14 Nov: 0.748 against 0.97 and more) is proven at kMinAuditPairs.
    static_assert(kDominantRatio == 0.85 && kDominantMargin == 1.2 && kDominantWinShare == 0.9);
    audit.Start(12);
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.97)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.97)) == AuditState::eProven);
    CHECK(audit.Best() == 5u && audit.Pairs() == kMinAuditPairs && Close(audit.BestRatio(), 0.75));
    // Another reading within kDominantMargin: not dominant, and over the ratio it is rejected in the end.
    audit.Start(12);
    for (uint32_t pair = 1; pair < kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.88)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.88)) == AuditState::eRejected);
    // Over kDominantRatio: not dominant either, however clear the margin.
    audit.Start(12);
    for (uint32_t pair = 1; pair < kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.86, 1.2)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.86, 1.2)) == AuditState::eRejected);
    // The cheapest in fewer than nine pairs in ten: not dominant.
    audit.Start(12);
    for (uint32_t index = 0; index < kRejectAuditPairs; ++index)
    {
        AuditPair pair = Pair(4000, 10.0, 5, 0.75, 1.0);
        if (index % 5 == 0) pair.warped[6] = pair.still / 2;   // another reading cheapest in one pair in five
        audit.Add(pair);
    }
    CHECK(audit.State() == AuditState::eRejected && audit.Best() == 5u);
}

void TestAuditStillFrames()
{
    Audit audit;
    audit.Start(12);
    // A picture that barely moved says nothing, however well a hypothesis does on it.
    for (uint32_t pair = 0; pair < 100; ++pair)
        CHECK(audit.Add(Pair(4000, 1.0, 7, 0.1)) == AuditState::eLearning);
    CHECK(audit.Pairs() == 0u && audit.Skipped() == 100u && audit.BestRatio() == 1.0);
    // Nor do too few points.
    CHECK(audit.Add(Pair(kMinAuditSamples - 1, 10.0, 7, 0.1)) == AuditState::eLearning);
    CHECK(audit.Pairs() == 0u && audit.Skipped() == 101u);
    // Both floors are met by exactly their values.
    const AuditPair atFloor = Pair(kMinAuditSamples, kMinStillCost, 7, 0.1);
    CHECK(atFloor.still == 3000u);
    CHECK(audit.Add(atFloor) == AuditState::eLearning);
    CHECK(audit.Pairs() == 1u && audit.Skipped() == 101u && audit.Best() == 7u);
    AuditPair under = atFloor;
    under.still -= 1;
    audit.Add(under);
    CHECK(audit.Pairs() == 1u && audit.Skipped() == 102u);
}

void TestAuditRejects()
{
    // No hypothesis gets under the ratio, nor clear of the others: the texture is not velocity in any reading tested.
    Audit audit;
    audit.Start(16);
    for (uint32_t pair = 1; pair < kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0)) == AuditState::eRejected);
    CHECK(audit.Pairs() == kRejectAuditPairs && audit.Best() == 3u && Close(audit.BestRatio(), 0.95));
    // No pair brings a rejected texture back: only time does (Rest), or a new start.
    CHECK(audit.Add(Pair(4000, 10.0, 3, 0.1)) == AuditState::eRejected);
    CHECK(audit.Pairs() == kRejectAuditPairs);
    audit.Start(16);
    CHECK(audit.State() == AuditState::eLearning && audit.Pairs() == 0u);

    // Cheap in total, but the cheapest in only half of the pairs: not a decoding either.
    audit.Start(12);
    for (uint32_t index = 0; index < kRejectAuditPairs; ++index)
    {
        AuditPair pair = Pair(4000, 10.0, 1, 0.9, 1.2);
        pair.warped[0] = index % 2 ? pair.still : pair.still / 10;
        audit.Add(pair);
        CHECK(audit.State() != AuditState::eProven);
    }
    CHECK(audit.State() == AuditState::eRejected && audit.Best() == 0u);
    CHECK(audit.BestRatio() <= kProvenRatio);

    // A late start is still proven: the pairs before it only delay it.
    audit.Start(12);
    for (uint32_t pair = 0; pair < 20; ++pair)
        audit.Add(Pair(4000, 10.0, 4, 1.0, 1.0));
    CHECK(audit.State() == AuditState::eLearning);
    uint32_t pairs = 20;
    while (audit.State() == AuditState::eLearning && pairs < kRejectAuditPairs)
    {
        audit.Add(Pair(4000, 10.0, 4, 0.1, 1.0));
        ++pairs;
    }
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 4u && pairs < kRejectAuditPairs);
}

void TestAuditLosesProof()
{
    Audit audit;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 5, 0.4));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 5u);

    // Still frames are no part of a watch window.
    for (uint32_t pair = 0; pair < 3 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 0.5, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Skipped() == 3 * kWatchWindowPairs);
    // Windows in which it still predicts keep the proof, and add nothing to what proved it.
    for (uint32_t pair = 0; pair < 2 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.5)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Pairs() == kMinAuditPairs && Close(audit.BestRatio(), 0.4));
    // One bad pair in a good window does not lose it.
    for (uint32_t pair = 1; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.4)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 1.5)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 3u && Close(audit.WatchRatio(), (7 * 0.4 + 1.5) / 8));
    // A slow turn through animated scenery: the reading still beats "nothing moved", if narrowly, and keeps its proof
    // (alpha.2 dropped right readings at 0.95).
    for (uint32_t pair = 0; pair < 2 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.98)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 5u && Close(audit.WatchRatio(), 0.98));

    // The cost is back at "nothing moved": after kLostWindows windows in a row the proof is gone and learning starts
    // from nothing.
    for (uint32_t pair = 1; pair < kLostWindows * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eLearning);
    CHECK(audit.Losses() == 1u && audit.Pairs() == 0u && audit.BestRatio() == 1.0 && Close(audit.WatchRatio(), 1.0));
    CHECK(audit.Held() && audit.HeldBest() == 5u);

    // What the texture holds now can be proven in turn; the loss stays counted.
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eProven);
    CHECK(audit.Best() == 2u && audit.Losses() == 1u);
    // A second loss; the reading held is the one proven last.
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 2, 1.2));
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 2u && audit.HeldBest() == 2u);
}

// A proof carried to the velocity texture made again at another size: proven at once, kept while the picture bears
// it out, and lost as any proof is when it does not.
void TestAuditCarry()
{
    Audit audit;
    audit.Carry(12, nullptr, 5, true);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 5u && audit.FlipKnown() && audit.Pairs() == 0u);
    CHECK(audit.Losses() == 0u && audit.Windows() == 0u);
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.4)) == AuditState::eProven);
    CHECK(audit.Windows() == 1u && Close(audit.WatchRatio(), 0.4));
    // The picture says otherwise: gone after kLostWindows windows, and learning starts from nothing.
    for (uint32_t pair = 1; pair < kLostWindows * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eLearning);
    CHECK(audit.Losses() == 1u && audit.Pairs() == 0u && audit.Held() && audit.HeldBest() == 5u);
    // A reading the set does not have: a plain start.
    audit.Carry(4, nullptr, 9, true);
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == 0u);
    // A way up not settled yet stays open after the carry, as it was.
    audit.Carry(12, nullptr, 3, false);
    CHECK(audit.State() == AuditState::eProven && audit.FlipOpen() && !audit.FlipKnown());
}

// Elden Ring, 24 Nov 2026: switching HDR in the menu changed the whole picture's brightness between two frames. One
// window like that no longer drops the proof; two in a row do, and learning again then takes the reading held before
// back on kReprovenRatio when the picture makes it the best again (0.741 and 0.782 there). Any other reading, and a
// fresh texture, still need kProvenRatio or dominance.
AuditPair CloseCall(uint32_t right, double rightRatio, uint32_t runnerUp, double runnerUpRatio)
{
    AuditPair pair = Pair(4000, 10.0, right, rightRatio);
    pair.warped[runnerUp] = static_cast<uint64_t>(static_cast<double>(pair.still) * runnerUpRatio);
    return pair;
}

void TestAuditReproves()
{
    Audit audit;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 5, 0.4));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 5u && !audit.Held());
    // One window at "nothing moved" (the HDR switch): the proof stays.
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 1u && Close(audit.WatchRatio(), 1.0));
    // A good window between two bad ones: never two in a row.
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.4)) == AuditState::eProven);
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 3u);
    // The second bad window in a row: lost, with the reading held.
    for (uint32_t pair = 1; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eLearning);
    CHECK(audit.Losses() == 1u && audit.Held() && audit.HeldBest() == 5u);
    // Learning again: the held reading is the best at 0.78, over kProvenRatio and not dominant (a partner-like reading
    // at 0.85): proven again after kMinAuditPairs.
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(CloseCall(5, 0.78, 6, 0.85)) == AuditState::eLearning);
    CHECK(audit.Add(CloseCall(5, 0.78, 6, 0.85)) == AuditState::eProven);
    CHECK(audit.Best() == 5u && audit.Losses() == 1u);
    // Over the looser bar too: not proven, and rejected in the end.
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 5, 1.0));
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 2u);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        audit.Add(CloseCall(5, 0.9, 6, 0.95));
    CHECK(audit.State() == AuditState::eRejected);

    // Another reading than the one held is held to the usual bar.
    Audit other;
    other.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        other.Add(Pair(4000, 10.0, 5, 0.4));
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        other.Add(Pair(4000, 10.0, 5, 1.0));
    CHECK(other.State() == AuditState::eLearning && other.HeldBest() == 5u);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        other.Add(CloseCall(2, 0.78, 3, 0.85));
    CHECK(other.State() == AuditState::eRejected);

    // A fresh texture holds nothing: the usual bar.
    Audit fresh;
    fresh.Start(12);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        fresh.Add(CloseCall(5, 0.78, 6, 0.85));
    CHECK(fresh.State() == AuditState::eRejected && !fresh.Held());

    // A reading carried over from an earlier run (LearnedMotion) and lost is held the same way.
    Audit carried;
    carried.Carry(12, nullptr, 5, false);
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        carried.Add(Pair(4000, 10.0, 5, 1.0));
    CHECK(carried.State() == AuditState::eLearning && carried.Held() && carried.HeldBest() == 5u);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        carried.Add(CloseCall(5, 0.74, 6, 0.81));
    CHECK(carried.State() == AuditState::eProven && carried.Best() == 5u);
}

void TestAuditRetries()
{
    Audit audit;
    audit.Start(12);
    CHECK(!audit.Rest() && audit.Rejections() == 0u);     // nothing to wait for while learning
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0));   // neither under the ratio nor dominant
    CHECK(audit.State() == AuditState::eRejected && audit.Rejections() == 1u);
    for (uint32_t frame = 1; frame < kRetryFrames; ++frame)
        CHECK(!audit.Rest());
    CHECK(audit.State() == AuditState::eRejected);
    CHECK(audit.Rest());
    CHECK(audit.State() == AuditState::eLearning && audit.Pairs() == 0u && audit.Rejections() == 1u && audit.BestRatio() == 1.0);
    // The first second of movement was a fade: this time the texture is proven.
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 3, 0.4));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 3u && !audit.Rest());

    // Rejected again and again: the wait doubles, up to kRetryFramesMax.
    audit.Start(12);
    uint32_t expected = kRetryFrames;
    for (uint32_t round = 0; round < 6; ++round)
    {
        for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
            audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0));   // neither under the ratio nor dominant
        CHECK(audit.State() == AuditState::eRejected && audit.Rejections() == round + 1);
        uint32_t frames = 1;
        while (!audit.Rest() && frames < 2 * kRetryFramesMax)
            ++frames;
        CHECK(frames == expected);
        expected = std::min(expected * 2, kRetryFramesMax);
    }
    CHECK(expected == kRetryFramesMax);
}

void TestAuditWayUp()
{
    Hypothesis list[kMaxHypotheses];
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, list);
    CHECK(count == 24u);
    // Subnautica's reading: uv, x-, y+, rows mirrored. Its partners are the upright uv x- readings, 1 and 3.
    const uint32_t right = 15, partner = 1;

    // The picture tells them apart from the start: which way up the texture is comes with the proof.
    Audit audit;
    audit.Start(count, list);
    CHECK(!audit.FlipKnown() && !audit.FlipOpen());
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, right, 0.5));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == right && audit.FlipKnown() && !audit.FlipOpen());
    CHECK(audit.Turns() == 0u && Close(audit.Ratio(right), 0.5) && Close(audit.Ratio(partner), 1.1) && audit.Wins(right) == kMinAuditPairs);
    CHECK(audit.Ratio(count) == 1.0 && audit.Wins(count) == 0u);

    // A camera that only turns left and right: an upright partner costs the same, and the earlier reading is taken.
    AuditPair alike = Pair(4000, 10.0, right, 0.5);
    alike.warped[partner] = alike.warped[right];
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(alike);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == partner && !audit.FlipKnown() && audit.FlipOpen());
    // More of the same settles nothing, and loses nothing.
    for (uint32_t pair = 0; pair < 3 * kOpenWindowPairs; ++pair)
        CHECK(audit.Add(alike) == AuditState::eProven);
    CHECK(audit.Best() == partner && audit.FlipOpen() && audit.Turns() == 0u && audit.Losses() == 0u);
    // The first steps forward do: the mirrored reading is far the cheaper one, and takes over without a new proof.
    uint32_t pairs = 0;
    while (audit.FlipOpen() && pairs < kOpenWindowPairs)
    {
        CHECK(audit.Add(Pair(4000, 10.0, right, 0.4)) == AuditState::eProven);
        ++pairs;
    }
    CHECK(audit.Best() == right && audit.FlipKnown() && audit.Turns() == 1u && audit.Losses() == 0u);
    CHECK(pairs < kOpenWindowPairs / 2);

    // An upright texture proven on such a turn stays as it is, and is known once its partners fall behind.
    AuditPair upright = Pair(4000, 10.0, 3, 0.5);
    upright.warped[15] = upright.warped[3];
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(upright);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 3u && audit.FlipOpen());
    for (uint32_t pair = 1; pair < kMinOpenPairs; ++pair)
    {
        audit.Add(Pair(4000, 10.0, 3, 0.4));
        CHECK(audit.FlipOpen());     // nothing is settled on fewer pairs than kMinOpenPairs
    }
    audit.Add(Pair(4000, 10.0, 3, 0.4));
    CHECK(audit.Best() == 3u && audit.FlipKnown() && audit.Turns() == 0u);

    // Without the set nothing has partners: known with the proof, as before mirrored readings existed.
    audit.Start(count);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(alike);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == partner && audit.FlipKnown());

    // A proof that is lost takes the way up with it.
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, right, 0.5));
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, right, 1.2));
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 1u && !audit.FlipKnown() && !audit.FlipOpen());
}

OrientSums Edges(uint32_t stored, double storedStep, uint32_t mirrored, double mirroredStep)
{
    OrientSums sums;
    sums.edges[0] = stored;
    sums.steps[0] = static_cast<uint32_t>(storedStep * stored);
    sums.edges[1] = mirrored;
    sums.steps[1] = static_cast<uint32_t>(mirroredStep * mirrored);
    return sums;
}

// floor.2: a reading against the image turned over (MirrorMap), and the audit and the edges' votes turned with it.
int IndexOf(const Hypothesis* list, uint32_t count, const char* name)
{
    for (uint32_t index = 0; index < count; ++index)
    {
        char text[32]{};
        DescribeHypothesis(list[index], text, sizeof(text));
        if (Same(text, name)) return int(index);
    }
    return -1;
}

void TestMirrorReadings()
{
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UNORM})
    {
        Hypothesis list[kMaxHypotheses];
        const uint32_t count = BuildHypotheses(format, list);
        uint32_t map[kMaxHypotheses]{};
        CHECK(count >= 24u && MirrorMap(list, count, map));
        for (uint32_t index = 0; index < count; ++index)
        {
            // Its own counterpart's counterpart, never itself, the same encoding and units, the other Y and way up.
            CHECK(map[index] < count && map[map[index]] == index && map[index] != index);
            CHECK(list[map[index]].bias == list[index].bias && list[map[index]].units == list[index].units
                && list[map[index]].signX == list[index].signX && list[map[index]].signY == -list[index].signY
                && list[map[index]].flipped != list[index].flipped);
        }
        // A set without the counterparts: no map.
        CHECK(!MirrorMap(list, 4, map) && !MirrorMap(nullptr, count, map) && !MirrorMap(list, 0, map));
    }

    Hypothesis list[kMaxHypotheses];
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, list);
    uint32_t map[kMaxHypotheses]{};
    CHECK(MirrorMap(list, count, map));
    // Subnautica, 5 Dec 2026: against the camera's texture and against the presented frame.
    const int camera = IndexOf(list, count, "plain/uv/x-/y-"), screen = IndexOf(list, count, "plain/uv/x-/y+/flip");
    CHECK(camera >= 0 && screen >= 0 && map[camera] == uint32_t(screen) && map[screen] == uint32_t(camera));

    // A proof turns with the image: proven, the way up as sure as before, the ratio the counterpart's now.
    Audit audit;
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, uint32_t(screen), 0.5));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == uint32_t(screen) && audit.FlipKnown());
    audit.Mirror(map);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == uint32_t(camera) && audit.FlipKnown());
    CHECK(Close(audit.Ratio(uint32_t(camera)), 0.5) && Close(audit.Ratio(uint32_t(screen)), 1.1));
    CHECK(audit.Wins(uint32_t(camera)) == kMinAuditPairs && audit.Wins(uint32_t(screen)) == 0u);
    // The watch goes on against the new image: the counterpart holds where the picture bears it out.
    for (uint32_t pair = 0; pair < 4 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, uint32_t(camera), 0.5)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u);

    // Learning turns too: half the pairs before, half after, one proof at the counterpart.
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs / 2; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, uint32_t(screen), 0.5)) == AuditState::eLearning);
    audit.Mirror(map);
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == uint32_t(camera) && audit.Pairs() == kMinAuditPairs / 2);
    for (uint32_t pair = kMinAuditPairs / 2; pair + 1 < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, uint32_t(camera), 0.5)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, uint32_t(camera), 0.5)) == AuditState::eProven);
    CHECK(audit.Best() == uint32_t(camera) && audit.Wins(uint32_t(camera)) == kMinAuditPairs);
    // A reading held across a loss turns as well (the looser bar is for the counterpart).
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, uint32_t(camera), 1.2, 1.2));
    CHECK(audit.State() == AuditState::eLearning && audit.Held() && audit.HeldBest() == uint32_t(camera));
    audit.Mirror(map);
    CHECK(audit.Held() && audit.HeldBest() == uint32_t(screen));
    // Not started, or no map: nothing changes.
    Audit empty;
    empty.Mirror(map);
    CHECK(empty.State() == AuditState::eLearning && empty.Best() == 0u);
    audit.Mirror(nullptr);
    CHECK(audit.HeldBest() == uint32_t(screen));

    // The edges' votes: the verdict turns over, the counts change places.
    Orientation orientation;
    OrientSums upright{};
    upright.edges[0] = upright.edges[1] = kMinOrientEdges;
    upright.steps[0] = 30 * kMinOrientEdges;
    upright.steps[1] = 10 * kMinOrientEdges;
    for (uint32_t vote = 0; vote < kMinOrientVotes; ++vote)
        orientation.Add(upright);
    CHECK(orientation.Verdict() == Orient::eUpright && orientation.Votes(false) == kMinOrientVotes && orientation.Votes(true) == 0u);
    orientation.Mirror();
    CHECK(orientation.Verdict() == Orient::eFlipped && orientation.Votes(true) == kMinOrientVotes && orientation.Votes(false) == 0u);
    orientation.Mirror();
    CHECK(orientation.Verdict() == Orient::eUpright);
    Orientation unknown;
    unknown.Mirror();
    CHECK(unknown.Verdict() == Orient::eUnknown);
}

// floor.2: the scene event given up, and tried again.
void TestSceneGiveUp()
{
    SceneGiveUp scene;
    CHECK(!scene.Off() && !scene.Retrying() && scene.Wait() == kSceneRetryFrames);
    // Nothing to try again while it is on.
    CHECK(scene.Retry(DlssMode::eDlaa, 0) == nullptr);
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 1));
    // A shown frame starts the count again.
    CHECK(!scene.Shown(true, DlssMode::eDlaa, 1) && scene.Unshown() == 0u);
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 1));
    CHECK(scene.Shown(false, DlssMode::eDlaa, 1) && scene.Off() && scene.GivenUp() == 1u);

    // The same mode and camera: tried again only after the wait.
    for (uint32_t event = 1; event < kSceneRetryFrames; ++event)
        CHECK(scene.Retry(DlssMode::eDlaa, 1) == nullptr);
    const char* why = scene.Retry(DlssMode::eDlaa, 1);
    CHECK(why && Same(why, "wait") && !scene.Off() && scene.Retrying() && scene.Retries() == 1u);
    // A retry is given up sooner, and the next wait is twice as long.
    for (uint32_t miss = 1; miss < kSceneRetryUnshown; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 1));
    CHECK(scene.Shown(false, DlssMode::eDlaa, 1) && scene.Off() && scene.Wait() == 2 * kSceneRetryFrames && scene.GivenUp() == 2u);
    for (uint32_t event = 1; event < 2 * kSceneRetryFrames; ++event)
        CHECK(scene.Retry(DlssMode::eDlaa, 1) == nullptr);
    CHECK(scene.Retry(DlssMode::eDlaa, 1) != nullptr);
    for (uint32_t miss = 0; miss < kSceneRetryUnshown; ++miss)
        scene.Shown(false, DlssMode::eDlaa, 1);
    CHECK(scene.Off() && scene.Wait() == 4 * kSceneRetryFrames);

    // Another camera (a scene loaded a new main camera): at once, as a retry.
    why = scene.Retry(DlssMode::eDlaa, 2);
    CHECK(why && Same(why, "camera") && scene.Retrying());
    // It works there: the wait is back to the first one, and misses count to the full limit again.
    CHECK(!scene.Shown(true, DlssMode::eDlaa, 2) && !scene.Retrying() && scene.Wait() == kSceneRetryFrames);
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 2));
    CHECK(scene.Shown(false, DlssMode::eDlaa, 2) && scene.Off());

    // Another mode in the menu: at once, a fresh start with the full limit.
    why = scene.Retry(DlssMode::eQuality, 2);
    CHECK(why && Same(why, "mode") && !scene.Off() && !scene.Retrying());
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eQuality, 2));
    CHECK(scene.Shown(false, DlssMode::eQuality, 2));

    // The wait doubles up to kSceneRetryFramesMax and no further.
    SceneGiveUp longer;
    for (uint32_t miss = 0; miss < kSceneUnshownLimit; ++miss)
        longer.Shown(false, DlssMode::eDlaa, 0);
    for (int round = 0; round < 8; ++round)
    {
        uint32_t events = 0;
        while (!longer.Retry(DlssMode::eDlaa, 0) && events < 2 * kSceneRetryFramesMax) ++events;
        CHECK(events + 1 <= kSceneRetryFramesMax);
        for (uint32_t miss = 0; miss < kSceneRetryUnshown; ++miss)
            longer.Shown(false, DlssMode::eDlaa, 0);
    }
    CHECK(longer.Off() && longer.Wait() == kSceneRetryFramesMax);
}

// optiupscale.3: on OptiScaler's route the ratio its menu asks for sets the render size, settled while it moves.
void TestOptiRatio()
{
    CHECK(ClampRatio(0.5) == kRatioMin && ClampRatio(1.5) == 1.5 && ClampRatio(6.0) == kRatioMax);
    CHECK(ClampRatio(std::numeric_limits<double>::quiet_NaN()) == kRatioMin);
    // Each mode's own scale is named as that mode; DLAA only at 1.
    for (uint32_t index = 1; index < kDlssModes; ++index)
        CHECK(uint32_t(DlssModeForScale(DlssModeScale(DlssMode(index)))) == index);
    CHECK(DlssModeForScale(1.0) == DlssMode::eDlaa && DlssModeForScale(1.0 / 1.01) == DlssMode::eQuality);
    CHECK(DlssModeForScale(1.0 / 1.3) == DlssMode::eQuality && DlssModeForScale(1.0 / 1.8) == DlssMode::eBalanced);
    CHECK(DlssModeForScale(1.0 / 2.2) == DlssMode::ePerformance && DlssModeForScale(1.0 / kRatioMax) == DlssMode::eUltraPerformance);
    // Any ratio OptiScaler's slider gives, at the sizes players use: the size it plans is named as the mode it stands
    // for (the gate's quality and the plan's mode agree).
    const uint32_t windows[][2] = {{3840, 2160}, {2560, 1440}, {1920, 1080}, {3440, 1440}, {1920, 1200}};
    for (const auto& window : windows)
        for (uint32_t step = 0; step <= 40; ++step) {
            const double ratio = 1.0 + 0.05 * double(step);
            const DlssMode mode = DlssModeForScale(1.0 / ratio);
            uint32_t width = 0, height = 0;
            CHECK(ScaleSize(mode == DlssMode::eDlaa ? 1.0 : 1.0 / ratio, window[0], window[1], width, height));
            CHECK(uint32_t(DlssQualityFor(width, height, window[0], window[1])) == uint32_t(mode));
        }
    uint32_t width = 7, height = 7;
    CHECK(!ScaleSize(0.0, 3840, 2160, width, height) && width == 0 && height == 0);
    CHECK(!ScaleSize(std::numeric_limits<double>::quiet_NaN(), 3840, 2160, width, height));
    CHECK(ScaleSize(1.0 / 1.3, 3840, 2160, width, height) && width == 2954 && height == 1662);

    // Auto preserves the legacy host ratio, including its per-quality selection. A fixed pick is feed-local.
    Settings plugin;
    plugin.dlssMode = DlssMode::eBalanced;
    int hostCalls = 0;
    const auto host = [&](DlssMode selected) {
        ++hostCalls;
        return selected == DlssMode::eBalanced ? 2.25 : 1.0;
    };
    CHECK(plugin.optiDlssMode == DlssMode::eGame && OptiDlssRatio(plugin, host) == 2.25);
    CHECK(!std::wcscmp(OptiDlssModeKey(plugin.optiDlssMode), L"auto"));
    for (uint32_t index = 1; index < kDlssModes; ++index) {
        plugin.optiDlssMode = ParseDlssMode(OptiDlssModeKey(DlssMode(index)));
        const double scale = 1.0 / OptiDlssRatio(plugin, host);
        CHECK(DlssModeForScale(scale) == DlssMode(index));
        CHECK(ScaleSize(scale, 3840, 2160, width, height));
        CHECK(uint32_t(DlssQualityFor(width, height, 3840, 2160)) == index);
    }
    CHECK(plugin.dlssMode == DlssMode::eBalanced && hostCalls == 1);
    plugin.optiDlssMode = ParseDlssMode(L"auto");
    CHECK(OptiDlssRatio(plugin, host) == 2.25 && hostCalls == 2);
    plugin.optiDlssMode = ParseDlssMode(L"bogus");
    CHECK(OptiDlssRatio(plugin, host) == 2.25 && hostCalls == 3);

    // The first ratio is taken at once; one that moves is taken once it held still for kRatioSettleMs.
    RatioSettle settle;
    CHECK(settle.Taken() == 0.0);
    CHECK(settle.Update(1.0, 1000) == 1.0);
    CHECK(settle.Update(1.2, 1100) == 1.0 && settle.Update(1.4, 1200) == 1.0 && settle.Update(1.5, 1300) == 1.0);
    CHECK(settle.Update(1.5, 1300 + kRatioSettleMs - 1) == 1.0);
    CHECK(settle.Update(1.5, 1300 + kRatioSettleMs) == 1.5 && settle.Taken() == 1.5);
    CHECK(settle.Update(1.5, 9000) == 1.5);
    // Kept to DLSS's modes: past 3 is 3, below 1 (OptiScaler's extended limits) is DLAA.
    CHECK(settle.Update(6.0, 10000) == 1.5 && settle.Update(6.0, 10000 + kRatioSettleMs) == kRatioMax);
    CHECK(settle.Update(0.5, 20000) == kRatioMax && settle.Update(0.5, 20000 + kRatioSettleMs) == kRatioMin);
    // A clock that went back starts no change.
    CHECK(settle.Update(2.0, 30000) == kRatioMin && settle.Update(2.0, 100) == kRatioMin);
    settle.Reset();
    CHECK(settle.Taken() == 0.0 && settle.Update(2.0, 0) == 2.0);

    // The plan takes the ratio's own size for its mode; until the vectors are proven, DLAA's.
    ResolutionInputs in;
    in.mode = DlssModeForScale(1.0 / 1.3);
    in.scale = 1.0 / 1.3;
    in.bridged = in.atWindow = in.dlss = in.engine = true;
    in.gameWidth = in.windowWidth = 3840;
    in.gameHeight = in.windowHeight = 2160;
    ResolutionStep step = PlanResolution(in);
    CHECK(step.ask && step.mode == DlssMode::eQuality && step.width == 2954 && step.height == 1662 && Same(step.why, "asking"));
    in.gameWidth = 2954;
    in.gameHeight = 1662;
    step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "at_mode"));
    // Quality's own size is another size here: asked.
    in.scale = 0.0;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 2560 && step.height == 1440);
    in.scale = 1.0 / 1.3;
    in.ready = false;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    step = PlanResolution(in);
    CHECK(!step.ask && step.mode == DlssMode::eDlaa && step.width == 3840 && Same(step.why, "waiting_for_motion"));
    // DLAA, OptiScaler's default, at the window's size: nothing to ask.
    ResolutionInputs dlaa = in;
    dlaa.mode = DlssMode::eDlaa;
    dlaa.scale = 0.0;
    dlaa.ready = true;
    step = PlanResolution(dlaa);
    CHECK(!step.ask && Same(step.why, "at_mode") && step.width == 3840 && step.height == 2160);
}

// floor.2: the menu's mode keeps its size while a proof of the chain is learned again, for a while.
void TestScaleRecovery()
{
    ResolutionInputs in;
    in.mode = DlssMode::ePerformance;
    in.windowWidth = 3840;
    in.windowHeight = 2160;
    in.gameWidth = 1920;
    in.gameHeight = 1080;
    in.atWindow = in.engine = in.dlss = in.bridged = in.ready = true;
    ScaleRecovery watch;
    for (unsigned i = 0; i < 90; ++i) watch.Observe(in, true, true);
    CHECK(!watch.blocked && watch.width == 1920 && watch.height == 1080); // player's own change
    watch.owned = true;
    for (unsigned i = 1; i < ScaleRecovery::kMissingFrames; ++i) watch.Observe(in, true, true);
    CHECK(!watch.blocked);
    watch.Observe(in, true, false);
    CHECK(!watch.misses);
    for (unsigned i = 0; i < ScaleRecovery::kMissingFrames; ++i) watch.Observe(in, true, true);
    CHECK(watch.blocked);
    auto restore = in;
    restore.mode = DlssMode::eDlaa;
    const auto step = PlanResolution(restore);
    CHECK(step.ask && step.width == 3840 && step.height == 2160);
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    watch.Observe(in, true, false);
    CHECK(watch.blocked);  // no repeated resize oscillation
    in.mode = DlssMode::eQuality;
    watch.Observe(in, true, true);
    CHECK(!watch.blocked && !watch.owned && watch.width == 2560 && watch.height == 1440);
    watch.Observe(in, false, true);
    CHECK(!watch.width && !watch.blocked);
    // Unity URP multiplies by a single-precision scale and truncates, including custom OptiScaler ratios.
    in.mode = DlssMode::eBalanced;
    CHECK(PlanResolution(in).height == 1253);
    in.urp = true;
    in.gameWidth = 2227;
    in.gameHeight = 1252;
    CHECK(!PlanResolution(in).ask && PlanResolution(in).height == 1252);
    watch.Observe(in, true, false);
    CHECK(watch.width == in.gameWidth && watch.height == in.gameHeight);
    in.mode = DlssMode::eQuality;
    in.scale = 0.625;
    CHECK(PlanResolution(in).width == 2400 && PlanResolution(in).height == 1350);
    in.ready = false;
    CHECK(PlanResolution(in).width == 3840 && PlanResolution(in).height == 2160);
    in.ready = true;
    in.scale = 0;
    in.mode = DlssMode::eUltraPerformance;
    CHECK(PlanResolution(in).width == 1280 && PlanResolution(in).height == 720);
    in.windowWidth = 2560;
    in.windowHeight = 1440;
    CHECK(PlanResolution(in).width == 853 && PlanResolution(in).height == 480);
}

void TestResolutionReady()
{
    CHECK(ResolutionReady(true, AuditState::eLearning, false, 0));
    CHECK(ResolutionReady(false, AuditState::eProven, false, 0));
    CHECK(!ResolutionReady(false, AuditState::eLearning, false, 0));
    CHECK(ResolutionReady(false, AuditState::eLearning, true, 0));
    CHECK(ResolutionReady(false, AuditState::eLearning, true, kRelearnHoldFrames - 1));
    CHECK(!ResolutionReady(false, AuditState::eLearning, true, kRelearnHoldFrames));
    CHECK(!ResolutionReady(false, AuditState::eRejected, true, 0));
    CHECK(ResolutionReady(true, AuditState::eRejected, false, 0));
}

// gameinputs.6: DLSS's vectors. The game's proven ones first; in a game that draws none (XCOM 2), the picture camera's
// once a fit of it held, unless DlssCameraMotion=0; zero vectors only where DlssMotion=any allows them.
void TestDlssMotion()
{
    // composed, gameProven, pictureFit, cameraSwitch, anyMotion
    CHECK(DlssMotionFor(false, true, true, true, true) == DlssMotion::eNone);
    CHECK(DlssMotionFor(true, true, true, true, true) == DlssMotion::eGame);
    CHECK(DlssMotionFor(true, true, false, false, false) == DlssMotion::eGame);
    CHECK(DlssMotionFor(true, false, true, true, false) == DlssMotion::ePicture);
    CHECK(DlssMotionFor(true, false, true, true, true) == DlssMotion::ePicture);
    // No fit held yet: DLSS waits, as before.
    CHECK(DlssMotionFor(true, false, false, true, false) == DlssMotion::eNone);
    // Switched off: as before (waits, or zero vectors with DlssMotion=any).
    CHECK(DlssMotionFor(true, false, true, false, false) == DlssMotion::eNone);
    CHECK(DlssMotionFor(true, false, true, false, true) == DlssMotion::eAny);
    CHECK(DlssMotionFor(true, false, false, true, true) == DlssMotion::eAny);
    CHECK(Same(DlssMotionName(DlssMotion::ePicture), "picture_camera") && Same(DlssMotionName(DlssMotion::eNone), "none"));
    // On by default (test builds: no opt-in).
    Settings settings;
    CHECK(settings.dlssCameraMotion && !settings.dlssAnyMotion);
}

void TestOrientation()
{
    Orientation orientation;
    CHECK(orientation.Verdict() == Orient::eUnknown && orientation.Votes(false) == 0u && orientation.Votes(true) == 0u);
    // Too few edges either way is no vote; a frame that measured nothing brings none at all.
    CHECK(orientation.Add(OrientSums{}) == Orient::eUnknown);
    CHECK(orientation.Add(Edges(kMinOrientEdges - 1, 30.0, 5000, 5.0)) == Orient::eUnknown);
    CHECK(orientation.Add(Edges(5000, 30.0, kMinOrientEdges - 1, 5.0)) == Orient::eUnknown);
    CHECK(orientation.Votes(false) == 0u && orientation.Votes(true) == 0u && orientation.Neither() == 0u);
    // Steps too much alike: counted, for neither.
    static_assert(kOrientShare == 1.25);
    CHECK(orientation.Add(Edges(1000, 10.0, 1000, 12.0)) == Orient::eUnknown);
    CHECK(orientation.Neither() == 1u && orientation.Votes(true) == 0u);
    // Subnautica: the mirrored reading's edges lie on the steeper luma.
    for (uint32_t vote = 1; vote < kMinOrientVotes; ++vote)
        CHECK(orientation.Add(Edges(1000, 9.0, 1000, 26.0)) == Orient::eUnknown);
    CHECK(orientation.Add(Edges(1000, 9.0, 1000, 26.0)) == Orient::eFlipped);
    CHECK(orientation.Votes(true) == kMinOrientVotes && orientation.Votes(false) == 0u);
    // A few frames that say otherwise change nothing...
    for (uint32_t vote = 0; vote < kMinOrientVotes / kOrientMajority; ++vote)
        orientation.Add(Edges(1000, 26.0, 1000, 9.0));
    CHECK(orientation.Verdict() == Orient::eFlipped && orientation.Votes(false) == kMinOrientVotes / kOrientMajority);
    // ...a steady run of them does, once they are the clear majority.
    uint32_t frames = 0;
    while (orientation.Verdict() == Orient::eFlipped && frames < 4 * kOrientWindowVotes)
    {
        orientation.Add(Edges(1000, 26.0, 1000, 9.0));
        ++frames;
    }
    CHECK(orientation.Verdict() == Orient::eUpright && orientation.Votes(false) >= kOrientMajority * orientation.Votes(true));
    // The counts are halved at the window, so neither can run away.
    for (uint32_t vote = 0; vote < 4 * kOrientWindowVotes; ++vote)
        orientation.Add(Edges(1000, 26.0, 1000, 9.0));
    CHECK(orientation.Votes(false) + orientation.Votes(true) < kOrientWindowVotes && orientation.Verdict() == Orient::eUpright);
    orientation.Reset();
    CHECK(orientation.Verdict() == Orient::eUnknown && orientation.Votes(false) == 0u && orientation.Neither() == 0u);
    CHECK(Same(OrientName(Orient::eUnknown), "unknown") && Same(OrientName(Orient::eUpright), "upright")
        && Same(OrientName(Orient::eFlipped), "flipped"));
}

void TestDecideFlip()
{
    // The setting wins.
    FlipDecision decision = DecideFlip(Flip::eOn, true, false, Orient::eUpright);
    CHECK(decision.flipped && decision.source == FlipSource::eSetting);
    decision = DecideFlip(Flip::eOff, true, true, Orient::eFlipped);
    CHECK(!decision.flipped && decision.source == FlipSource::eSetting);
    // Then a velocity reading the picture has told from its mirror image.
    decision = DecideFlip(Flip::eAuto, true, true, Orient::eUpright);
    CHECK(decision.flipped && decision.source == FlipSource::eVelocity);
    decision = DecideFlip(Flip::eAuto, true, false, Orient::eFlipped);
    CHECK(!decision.flipped && decision.source == FlipSource::eVelocity);
    // Then the image's edges; a reading that is still open says nothing.
    decision = DecideFlip(Flip::eAuto, false, false, Orient::eFlipped);
    CHECK(decision.flipped && decision.source == FlipSource::eEdges);
    decision = DecideFlip(Flip::eAuto, false, true, Orient::eUpright);
    CHECK(!decision.flipped && decision.source == FlipSource::eEdges);
    // Nothing known: as stored.
    decision = DecideFlip(Flip::eAuto, false, true, Orient::eUnknown);
    CHECK(!decision.flipped && decision.source == FlipSource::eNone);
    decision = DecideFlip(Flip::eAuto, false, true, Orient::eUnknown, FlipDecision{});
    CHECK(!decision.flipped && decision.source == FlipSource::eNone);
    // What the picture said is kept when nothing says anything any more, for as long as that lasts...
    for (const FlipSource source : {FlipSource::eVelocity, FlipSource::eEdges, FlipSource::eKept})
        for (const bool flipped : {false, true}) {
            decision = DecideFlip(Flip::eAuto, false, !flipped, Orient::eUnknown, FlipDecision{flipped, source});
            CHECK(decision.flipped == flipped && decision.source == FlipSource::eKept);
        }
    // ...what a setting said is not, and anything that speaks now is heard over what was kept.
    decision = DecideFlip(Flip::eAuto, false, false, Orient::eUnknown, FlipDecision{true, FlipSource::eSetting});
    CHECK(!decision.flipped && decision.source == FlipSource::eNone);
    decision = DecideFlip(Flip::eAuto, false, false, Orient::eUpright, FlipDecision{true, FlipSource::eKept});
    CHECK(!decision.flipped && decision.source == FlipSource::eEdges);
    decision = DecideFlip(Flip::eAuto, true, false, Orient::eUnknown, FlipDecision{true, FlipSource::eKept});
    CHECK(!decision.flipped && decision.source == FlipSource::eVelocity);
    decision = DecideFlip(Flip::eOff, false, false, Orient::eUnknown, FlipDecision{true, FlipSource::eKept});
    CHECK(!decision.flipped && decision.source == FlipSource::eSetting);
    CHECK(Same(FlipSourceName(FlipSource::eNone), "none") && Same(FlipSourceName(FlipSource::eSetting), "setting")
        && Same(FlipSourceName(FlipSource::eVelocity), "velocity") && Same(FlipSourceName(FlipSource::eEdges), "edges")
        && Same(FlipSourceName(FlipSource::eKept), "kept"));
}

void TestDecide()
{
    // Not attached, or no depth yet: nothing is generated whatever else is known.
    FeedInputs in;
    FeedDecision decision = Decide(in);
    CHECK(decision.state == FeedState::eOff && decision.motion == MotionSource::eNone && !decision.generate);
    in.depth = in.candidate = true;
    in.audit = AuditState::eProven;
    decision = Decide(in);
    CHECK(decision.state == FeedState::eOff && decision.motion == MotionSource::eNone && !decision.generate);
    in.attached = true;
    in.depth = false;
    decision = Decide(in);
    CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);

    struct Row
    {
        bool candidate;
        AuditState audit;
        MotionMode mode;
        FeedState state;
        MotionSource motion;
        bool generate;
    };
    static constexpr Row kTable[] = {
        {true, AuditState::eProven, MotionMode::eAuto, FeedState::eReady, MotionSource::eVelocity, true},
        {true, AuditState::eProven, MotionMode::eProven, FeedState::eReady, MotionSource::eVelocity, true},
        {true, AuditState::eProven, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {true, AuditState::eLearning, MotionMode::eAuto, FeedState::eLearning, MotionSource::eZero, true},
        {true, AuditState::eLearning, MotionMode::eProven, FeedState::eLearning, MotionSource::eNone, false},
        {true, AuditState::eLearning, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {true, AuditState::eRejected, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
        {true, AuditState::eRejected, MotionMode::eProven, FeedState::eDepthOnly, MotionSource::eNone, false},
        {true, AuditState::eRejected, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eProven, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eProven, MotionMode::eProven, FeedState::eDepthOnly, MotionSource::eNone, false},
        {false, AuditState::eLearning, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eLearning, MotionMode::eProven, FeedState::eDepthOnly, MotionSource::eNone, false},
        {false, AuditState::eLearning, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eRejected, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
    };
    int row = 0;
    for (const Row& expected : kTable)
    {
        in = FeedInputs{};
        in.attached = in.depth = true;
        in.candidate = expected.candidate;
        in.audit = expected.audit;
        in.mode = expected.mode;
        decision = Decide(in);
        if (decision.state != expected.state || decision.motion != expected.motion || decision.generate != expected.generate)
        {
            std::printf("FAILED Decide row %d: state=%s motion=%s generate=%d\n", row, FeedStateName(decision.state),
                MotionSourceName(decision.motion), decision.generate ? 1 : 0);
            ++gFailures;
        }
        ++row;
    }

    // floor.1. With PictureCamera the same table holds, but wherever it gave zero vectors on its own word (Motion=auto)
    // the camera's motion comes from the picture; Motion=zero still means zero, and proven vectors stay the game's.
    row = 0;
    for (const Row& expected : kTable)
    {
        in = FeedInputs{};
        in.attached = in.depth = true;
        in.candidate = expected.candidate;
        in.audit = expected.audit;
        in.mode = expected.mode;
        in.pictureCamera = true;
        decision = Decide(in);
        const MotionSource motion = expected.motion == MotionSource::eZero && expected.mode == MotionMode::eAuto
            ? MotionSource::ePicture : expected.motion;
        if (decision.state != expected.state || decision.motion != motion || decision.generate != expected.generate)
        {
            std::printf("FAILED Decide row %d with the picture camera: state=%s motion=%s generate=%d\n", row,
                FeedStateName(decision.state), MotionSourceName(decision.motion), decision.generate ? 1 : 0);
            ++gFailures;
        }
        // PictureOnly changes nothing while there is a depth.
        in.pictureOnly = true;
        const FeedDecision both = Decide(in);
        CHECK(both.state == decision.state && both.motion == decision.motion && both.generate == decision.generate);
        ++row;
    }
    // Without the scene's depth: fed all the same under PictureOnly, on a flat far plane, with the camera's motion from
    // the picture or with zero vectors; whatever the audit says of a velocity texture (its vectors need their depth).
    for (const bool candidate : {false, true})
        for (const AuditState audit : {AuditState::eLearning, AuditState::eProven, AuditState::eRejected})
        {
            in = FeedInputs{};
            in.attached = true;
            in.candidate = candidate;
            in.audit = audit;
            decision = Decide(in);
            CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);
            in.pictureCamera = true;   // the picture camera alone does not feed a game without depth
            decision = Decide(in);
            CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);
            in.pictureOnly = true;
            decision = Decide(in);
            CHECK(decision.state == FeedState::ePictureOnly && decision.motion == MotionSource::ePicture && decision.generate);
            in.pictureCamera = false;
            decision = Decide(in);
            CHECK(decision.state == FeedState::ePictureOnly && decision.motion == MotionSource::eZero && decision.generate);
            in.pictureCamera = true;
            in.mode = MotionMode::eZero;
            decision = Decide(in);
            CHECK(decision.state == FeedState::ePictureOnly && decision.motion == MotionSource::eZero && decision.generate);
            // Motion=proven waits for proof, and proof for a depth.
            in.mode = MotionMode::eProven;
            decision = Decide(in);
            CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);
            // Not attached: nothing, whatever the switches.
            in.mode = MotionMode::eAuto;
            in.attached = false;
            decision = Decide(in);
            CHECK(decision.state == FeedState::eOff && decision.motion == MotionSource::eNone && !decision.generate);
        }
    // The switches' defaults: all three on (test builds do not hide them).
    const Settings defaults;
    CHECK(defaults.pictureOnly && defaults.pictureCamera && defaults.unityVectors);
    // The two diagnostics that hide what was found are off unless asked for.
    CHECK(!defaults.ignoreDepth && !defaults.ignoreVelocity);

    CHECK(Same(FeedStateName(FeedState::eOff), "off"));
    CHECK(Same(FeedStateName(FeedState::eWatching), "watching"));
    CHECK(Same(FeedStateName(FeedState::eLearning), "learning"));
    CHECK(Same(FeedStateName(FeedState::eReady), "ready"));
    CHECK(Same(FeedStateName(FeedState::eDepthOnly), "depth_only"));
    CHECK(Same(FeedStateName(FeedState::ePictureOnly), "picture_only"));
    CHECK(Same(MotionSourceName(MotionSource::eNone), "none"));
    CHECK(Same(MotionSourceName(MotionSource::eZero), "zero"));
    CHECK(Same(MotionSourceName(MotionSource::eVelocity), "velocity"));
    CHECK(Same(MotionSourceName(MotionSource::ePicture), "picture"));
}

// ---------------------------------------------------------------- DLSS Super Resolution / DLAA
// The DLSS mode the menu picks: its key in the settings file, its size in a window, and when the game is asked.
void TestDlssMode()
{
    CHECK(ParseDlssMode(nullptr) == DlssMode::eGame && ParseDlssMode(L"") == DlssMode::eGame);
    CHECK(ParseDlssMode(L"nonsense") == DlssMode::eGame);
    CHECK(ParseDlssMode(L"ultraperformance") == DlssMode::eUltraPerformance);
    for (uint32_t index = 0; index < kDlssModes; ++index)
        CHECK(ParseDlssMode(DlssModeKey(DlssMode(index))) == DlssMode(index));
    CHECK(Settings{}.dlssMode == DlssMode::eGame);
    // [SceneFeed] CameraMotion: auto unless asked (unityview.1); each name reads back as its mode. Auto is judged on a
    // frame with the game's own camera, the game's vectors with a fitted one; the others stand as they are.
    CHECK(Settings{}.cameraMotion == CameraMotion::eAuto);
    CHECK(ParseCameraMotion(nullptr) == CameraMotion::eAuto && ParseCameraMotion(L"") == CameraMotion::eAuto
        && ParseCameraMotion(L"nonsense") == CameraMotion::eAuto && ParseCameraMotion(L"Camera") == CameraMotion::eAll
        && ParseCameraMotion(L"GAME") == CameraMotion::eGame);
    CHECK(CameraMotionFor(CameraMotion::eAuto, true) == CameraMotion::eJudged
        && CameraMotionFor(CameraMotion::eAuto, false) == CameraMotion::eGame
        && CameraMotionFor(CameraMotion::eGame, true) == CameraMotion::eGame
        && CameraMotionFor(CameraMotion::eAll, false) == CameraMotion::eAll
        && CameraMotionFor(CameraMotion::eJudged, false) == CameraMotion::eJudged);
    // [SceneFeed] CameraRead (unityview.1's UnityView; gamecam.1): on unless asked.
    CHECK(Settings{}.cameraRead);
    for (const CameraMotion mode : {CameraMotion::eGame, CameraMotion::eAll, CameraMotion::eJudged, CameraMotion::eAuto}) {
        wchar_t name[16]{};
        for (size_t at = 0; CameraMotionName(mode)[at] && at + 1 < std::size(name); ++at) name[at] = wchar_t(CameraMotionName(mode)[at]);
        CHECK(ParseCameraMotion(name) == mode);
    }

    // Each mode's size in a window is named as that mode again, at the sizes players use.
    const uint32_t windows[][2] = {{3840, 2160}, {2560, 1440}, {1920, 1080}, {3440, 1440}, {1920, 1200}};
    for (const auto& window : windows)
        for (uint32_t index = 1; index < kDlssModes; ++index) {
            uint32_t width = 0, height = 0;
            CHECK(DlssModeSize(DlssMode(index), window[0], window[1], width, height));
            CHECK(uint32_t(DlssQualityFor(width, height, window[0], window[1])) == index);
        }
    uint32_t width = 7, height = 7;
    CHECK(!DlssModeSize(DlssMode::eGame, 3840, 2160, width, height) && width == 0 && height == 0);
    CHECK(!DlssModeSize(DlssMode::eQuality, 0, 2160, width, height));
    CHECK(DlssModeSize(DlssMode::eQuality, 3840, 2160, width, height) && width == 2560 && height == 1440);
    CHECK(DlssModeSize(DlssMode::eBalanced, 3840, 2160, width, height) && width == 2227 && height == 1253);
    CHECK(DlssModeSize(DlssMode::ePerformance, 3840, 2160, width, height) && width == 1920 && height == 1080);
    CHECK(DlssModeSize(DlssMode::eUltraPerformance, 3840, 2160, width, height) && width == 1280 && height == 720);
    CHECK(DlssModeSize(DlssMode::eDlaa, 3840, 2160, width, height) && width == 3840 && height == 2160);

    // A Unity game behind the bridge at its window's size, Quality picked: asked once.
    ResolutionInputs in;
    in.mode = DlssMode::eQuality;
    in.bridged = in.atWindow = in.dlss = in.engine = true;
    in.gameWidth = in.windowWidth = 3840;
    in.gameHeight = in.windowHeight = 2160;
    ResolutionStep step = PlanResolution(in);
    CHECK(step.ask && step.width == 2560 && step.height == 1440 && Same(step.why, "asking"));
    // On its way, then asked: not again until the game has been at the size.
    in.busy = true;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "asking"));
    in.busy = false;
    in.askedMode = DlssMode::eQuality;
    in.askedWidth = 2560;
    in.askedHeight = 1440;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "asked"));
    // The game took it.
    in.asks = 1;
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "at_mode") && step.width == 2560);
    // It leaves the size again (its own saved resolution on loading a save, or the player in its options): asked
    // again, up to kResolutionAsks times for one mode and window size.
    in.reached = true;
    in.gameWidth = 1920;
    in.gameHeight = 1080;
    CHECK(PlanResolution(in).ask);
    in.asks = kResolutionAsks - 1;
    CHECK(PlanResolution(in).ask);
    in.asks = kResolutionAsks;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "gave_up"));
    in.reached = false;
    in.asks = 1;
    // Another mode, or another window size, is a new ask.
    in.mode = DlssMode::ePerformance;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "at_mode"));
    in.mode = DlssMode::eDlaa;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 3840 && step.height == 2160);
    in.mode = DlssMode::eQuality;
    in.windowWidth = 2560;
    in.windowHeight = 1440;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 1707 && step.height == 960 && step.mode == DlssMode::eQuality);

    // Until the motion vectors are proven DLSS cannot run: the game stays at its window's size, so a menu shown before
    // the proof is sharp; smaller (the proof was lost after it shrank), it is asked back up; proven, down to the mode.
    ResolutionInputs waiting;
    waiting.mode = DlssMode::eUltraPerformance;
    waiting.bridged = waiting.atWindow = waiting.dlss = waiting.engine = true;
    waiting.ready = false;
    waiting.gameWidth = waiting.windowWidth = 3840;
    waiting.gameHeight = waiting.windowHeight = 2160;
    step = PlanResolution(waiting);
    CHECK(!step.ask && Same(step.why, "waiting_for_motion") && step.mode == DlssMode::eDlaa && step.width == 3840);
    waiting.gameWidth = 1280;
    waiting.gameHeight = 720;
    step = PlanResolution(waiting);
    CHECK(step.ask && step.mode == DlssMode::eDlaa && step.width == 3840 && step.height == 2160);
    waiting.ready = true;
    step = PlanResolution(waiting);
    CHECK(!step.ask && Same(step.why, "at_mode") && step.mode == DlssMode::eUltraPerformance);
    waiting.gameWidth = 3840;
    waiting.gameHeight = 2160;
    step = PlanResolution(waiting);
    CHECK(step.ask && step.mode == DlssMode::eUltraPerformance && step.width == 1280 && step.height == 720);
    // DLAA picked: its size is the window's, proven or not.
    waiting.mode = DlssMode::eDlaa;
    waiting.ready = false;
    CHECK(Same(PlanResolution(waiting).why, "at_mode"));

    // Nothing is asked where it cannot work or would do harm.
    ResolutionInputs base = in;
    base.askedMode = DlssMode::eGame;
    base.askedWidth = base.askedHeight = 0;
    ResolutionInputs other = base;
    other.mode = DlssMode::eGame;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "game_decides") && PlanResolution(other).width == 0);
    other = base;
    other.bridged = false;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "d3d12_dlaa_only"));
    other = base;
    other.dlss = false;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "dlss_off"));
    // A presentation chain at the game's size would shrink with it, and the next ask with that.
    other = base;
    other.atWindow = false;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "not_at_window"));
    other = base;
    other.windowWidth = 0;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "no_window"));
    // Not Unity: the menu says what to pick in the game.
    other = base;
    other.engine = false;
    step = PlanResolution(other);
    CHECK(!step.ask && Same(step.why, "game_sets_resolution") && step.width == 1707 && step.height == 960);
}

// fromsoftres.1: FromSoftware's CS engine screen settings, found by their values (scene_feed/fromsoft_policy.h).
void PutInts(std::vector<uint8_t>& bytes, size_t at, std::initializer_list<int32_t> values)
{
    for (const int32_t value : values) {
        std::memcpy(bytes.data() + at, &value, sizeof(value));
        at += sizeof(value);
    }
}

void TestFromSoftScreen()
{
    namespace fs = scene_feed::fromsoft_policy;
    // As in Elden Ring 2.x: the current struct at +0x6C, the wanted one at +0xD0 (window 2560x1440, full screen and
    // borderless 3840x2160, borderless), other fields around them.
    std::vector<uint8_t> object(0x300, 0);
    PutInts(object, 0x08, {1, 3, 0x7FFF});
    PutInts(object, 0x6C, {2560, 1440, 3840, 2160, 3840, 2160, 2});
    PutInts(object, 0xD0, {2560, 1440, 3840, 2160, 3840, 2160, 2});
    fs::Found found = fs::FindScreenBlock(object.data(), object.size(), 3840, 2160);
    CHECK(found.found && found.current == 0x6C && found.wanted == 0xD0 && Same(found.why, "current_and_wanted"));
    CHECK(found.block.mode == 2 && found.candidates == 2 && found.shapes == 2);
    // fromsoftres.4: the ask goes into the wanted struct, borderless's pair (8-byte aligned in the object, as at +0xE0).
    fs::Write planned = fs::PlanWrite(found, 2560, 1440);
    CHECK(planned.write && planned.widthAt == 0xD0 + 16 && planned.heightAt == 0xD0 + 20 && planned.widthAt % 8 == 0);

    // While the ask waits for the engine (wanted 2560x1440, current still 3840x2160): the current struct where it was
    // found still reads as the game's; a fresh look cannot tell the two apart and finds nothing.
    PutInts(object, 0xD0, {2560, 1440, 3840, 2160, 2560, 1440, 2});
    fs::ScreenBlock block;
    CHECK(fs::ReadBlock(object.data(), object.size(), 0x6C, block) && fs::ScreenStruct(block, 3840, 2160, 2560, 1440));
    CHECK(fs::ReadBlock(object.data(), object.size(), 0xD0, block) && !fs::ScreenStruct(block, 3840, 2160));
    found = fs::FindScreenBlock(object.data(), object.size(), 3840, 2160);
    CHECK(!found.found && Same(found.why, "settings_changing") && found.shapes == 2);
    found = fs::FindScreenBlock(object.data(), object.size(), 3840, 2160, 2560, 1440);
    CHECK(!found.found && Same(found.why, "two_structs_unlike"));
    // Applied: the engine copied the wanted struct over the current one; until the game renders 2560x1440 the current
    // struct reads as the game's by the size asked, then by the game's own.
    PutInts(object, 0x6C, {2560, 1440, 3840, 2160, 2560, 1440, 2});
    CHECK(fs::ReadBlock(object.data(), object.size(), 0x6C, block) && fs::ScreenStruct(block, 3840, 2160, 2560, 1440));
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1440);
    CHECK(found.found && found.current == 0x6C && found.wanted == 0xD0 && found.block.width[2] == 2560 && found.block.height[2] == 1440);

    // Full screen: its own pair, in the wanted struct.
    PutInts(object, 0x6C, {2560, 1440, 2560, 1440, 3840, 2160, 1});
    PutInts(object, 0xD0, {2560, 1440, 2560, 1440, 3840, 2160, 1});
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1440);
    planned = fs::PlanWrite(found, 1920, 1080);
    CHECK(found.found && planned.write && planned.widthAt == 0xD0 + 8 && planned.heightAt == 0xD0 + 12);
    // A window is not asked: its resolution is the window's size, which would shrink with it.
    PutInts(object, 0x6C, {2560, 1440, 3840, 2160, 3840, 2160, 0});
    PutInts(object, 0xD0, {2560, 1440, 3840, 2160, 3840, 2160, 0});
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1440);
    planned = fs::PlanWrite(found, 1920, 1080);
    CHECK(found.found && !planned.write && Same(planned.why, "windowed"));
    // Nothing at the game's size: nothing found, and no write.
    found = fs::FindScreenBlock(object.data(), object.size(), 1280, 720);
    CHECK(!found.found && Same(found.why, "no_screen_struct") && found.shapes == 2);
    planned = fs::PlanWrite(found, 1920, 1080);
    CHECK(!planned.write && Same(planned.why, "no_screen_struct"));
    CHECK(!fs::FindScreenBlock(nullptr, 0, 3840, 2160).found);

    // One struct with no twin (another generation of the engine): it.
    std::vector<uint8_t> single(0x100, 0);
    PutInts(single, 0x20, {1920, 1080, 1920, 1080, 1920, 1080, 1});
    found = fs::FindScreenBlock(single.data(), single.size(), 1920, 1080);
    CHECK(found.found && found.current == 0x20 && found.wanted == SIZE_MAX && Same(found.why, "one_struct"));
    planned = fs::PlanWrite(found, 1280, 720);   // no twin: the one struct is written
    CHECK(planned.write && planned.widthAt == 0x20 + 8 && planned.heightAt == 0x20 + 12);
    // A mode beyond borderless, or a size no display has, is no struct.
    PutInts(single, 0x20, {1920, 1080, 1920, 1080, 1920, 1080, 3});
    CHECK(!fs::FindScreenBlock(single.data(), single.size(), 1920, 1080).found);
    PutInts(single, 0x20, {1920, 1080, 0, 0, 1920, 1080, 1});
    CHECK(!fs::FindScreenBlock(single.data(), single.size(), 1920, 1080).found);
    CHECK(fs::PlausibleSize(320, 200) && !fs::PlausibleSize(319, 200) && !fs::PlausibleSize(3840, 0));
    CHECK(Same(fs::ScreenModeName(2), "borderless") && Same(fs::ScreenModeName(1), "full_screen") && Same(fs::ScreenModeName(7), "unknown"));
}

// fromsoftres.2: the engine's window class found by its RTTI where MSVC puts it: the type descriptor (with the name) in
// writable data, the complete object locator and the vtable in read-only data. fromsoftres.1 looked for the name in
// read-only data only and never found Elden Ring's (2.7.2.0: all 11,260 class names are in .data).
void PutU32(std::vector<uint8_t>& bytes, size_t at, uint32_t value) { std::memcpy(bytes.data() + at, &value, sizeof(value)); }
void PutU64(std::vector<uint8_t>& bytes, size_t at, uint64_t value) { std::memcpy(bytes.data() + at, &value, sizeof(value)); }

void TestFromSoftRtti()
{
    namespace fs = scene_feed::fromsoft_policy;
    static const char kName[] = ".?AVCSWindowImp@CS@@";
    // An image of 0x4000 bytes: code at 0x1000, read-only data at 0x2000, writable data at 0x3000.
    std::vector<uint8_t> image(0x4000, 0);
    const uint8_t* base = image.data();
    const fs::ImagePart parts[] = {
        {base + 0x1000, 0x1000, false, false},   // .text
        {base + 0x2000, 0x1000, true, false},    // .rdata
        {base + 0x3000, 0x1000, false, true},    // .data
    };
    const auto find = [&]() { return fs::FindClassVtable(base, parts, std::size(parts), kName, sizeof(kName)); };
    // Code that happens to hold the name is never read as a descriptor.
    std::memcpy(image.data() + 0x1100, kName, sizeof(kName));
    fs::ClassVtable found = find();
    CHECK(!found.vtable && found.names == 0 && Same(found.why, "no_name"));

    // The type descriptor at .data+0x200 (its name 16 bytes in), as MSVC lays it out.
    const uint32_t descriptor = 0x3200;
    std::memcpy(image.data() + descriptor + 16, kName, sizeof(kName));
    found = find();
    CHECK(!found.vtable && found.names == 1 && found.locators == 0 && Same(found.why, "no_locator"));
    // Its complete object locator at .rdata+0x500: signature 1, offset 0, cdOffset 0, descriptor, hierarchy, itself.
    const uint32_t locator = 0x2500;
    PutU32(image, locator + 0, 1);
    PutU32(image, locator + 12, descriptor);
    PutU32(image, locator + 16, 0x2580);
    PutU32(image, locator + 20, locator);
    // A base class descriptor names the same descriptor at its start (not a locator: signature 0, no self).
    PutU32(image, 0x2600, descriptor);
    found = find();
    CHECK(!found.vtable && found.locators == 1 && found.vtables == 0 && Same(found.why, "no_vtable"));
    // The vtable after a pointer to the locator, at .rdata+0x808.
    PutU64(image, 0x2800, uint64_t(reinterpret_cast<uintptr_t>(base + locator)));
    PutU64(image, 0x2808, uint64_t(reinterpret_cast<uintptr_t>(base + 0x1200)));
    found = find();
    CHECK(found.vtable == reinterpret_cast<uintptr_t>(base + 0x2808) && found.names == 1 && found.locators == 1
        && found.vtables == 1 && Same(found.why, "found"));

    // A copy of the name elsewhere in .data, ahead of the descriptor (a string, not a descriptor): the descriptor's is
    // still followed.
    std::memcpy(image.data() + 0x3040, kName, sizeof(kName));
    found = find();
    CHECK(found.vtable == reinterpret_cast<uintptr_t>(base + 0x2808) && found.names == 2 && Same(found.why, "found"));

    // A locator for the class at a non-zero offset (a secondary vtable of multiple inheritance) is not the one an
    // object starts with.
    std::vector<uint8_t> saved(image.begin() + locator, image.begin() + locator + 24);
    PutU32(image, locator + 4, 0x10);
    found = find();
    CHECK(!found.vtable && found.locators == 0 && Same(found.why, "no_locator"));
    std::copy(saved.begin(), saved.end(), image.begin() + locator);
    // A locator whose own RVA is wrong is no locator.
    PutU32(image, locator + 20, locator + 4);
    CHECK(!find().vtable);
    PutU32(image, locator + 20, locator);

    // Two vtables after pointers to the same class's locators: which one objects start with is unknown (fail closed).
    PutU64(image, 0x2900, uint64_t(reinterpret_cast<uintptr_t>(base + locator)));
    found = find();
    CHECK(!found.vtable && found.vtables == 2 && Same(found.why, "several_vtables"));
    PutU64(image, 0x2900, 0);

    // The layout fromsoftres.1 assumed (the descriptor in read-only data) is found too.
    std::vector<uint8_t> old(0x4000, 0);
    const uint8_t* oldBase = old.data();
    std::memcpy(old.data() + 0x2100 + 16, kName, sizeof(kName));
    PutU32(old, 0x2500, 1);
    PutU32(old, 0x2500 + 12, 0x2100);
    PutU32(old, 0x2500 + 20, 0x2500);
    PutU64(old, 0x2800, uint64_t(reinterpret_cast<uintptr_t>(oldBase + 0x2500)));
    const fs::ImagePart oldParts[] = {{oldBase + 0x1000, 0x1000, false, false}, {oldBase + 0x2000, 0x1000, true, false},
        {oldBase + 0x3000, 0x1000, false, true}};
    found = fs::FindClassVtable(oldBase, oldParts, 3, kName, sizeof(kName));
    CHECK(found.vtable == reinterpret_cast<uintptr_t>(oldBase + 0x2808) && Same(found.why, "found"));

    // Nothing to read.
    CHECK(!fs::FindClassVtable(nullptr, oldParts, 3, kName, sizeof(kName)).vtable);
    CHECK(Same(fs::FindClassVtable(base, nullptr, 0, kName, sizeof(kName)).why, "no_name"));
}

// fromsoftres.3: the engine's size lists in its window object, found by their shape in the game's memory (here a buffer
// at a made-up address), and what it made of an ask.
void TestFromSoftLists()
{
    namespace fs = scene_feed::fromsoft_policy;
    using Sizes = std::vector<std::pair<uint32_t, uint32_t>>;
    constexpr uint64_t kBase = 0x10000000;
    std::vector<uint8_t> memory(0x8000, 0);
    uint32_t reads = 0;
    const auto read = [&](uint64_t address, void* to, size_t bytes) {
        ++reads;
        if (address < kBase || address + bytes > kBase + memory.size()) return false;
        std::memcpy(to, memory.data() + (address - kBase), bytes);
        return true;
    };
    // A list object at `object` with its entries at `entries` (each size at 120 Hz, then once more at 60 Hz where `twice`).
    const auto putList = [&](size_t object, size_t entries, const Sizes& sizes, bool twice) {
        size_t count = 0;
        for (int pass = 0; pass < (twice ? 2 : 1); ++pass)
            for (const auto& size : sizes) {
                const size_t at = entries + 16 * count++;
                PutU32(memory, at, size.first);
                PutU32(memory, at + 4, size.second);
                PutU32(memory, at + 8, pass ? 60000u : 120000u);
                PutU32(memory, at + 12, 1000u);
            }
        PutU64(memory, object + 0x8, kBase + entries);
        PutU64(memory, object + 0x10, kBase + entries + 16 * count);
        PutU64(memory, object + 0x18, kBase + entries + 16 * (count + 2));
    };
    const Sizes window = {{1280, 720}, {1920, 1080}, {2560, 1440}};
    const Sizes full = {{1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
    const Sizes borderless = {{3840, 2160}};
    putList(0x100, 0x1000, window, false);
    putList(0x200, 0x2000, full, true);
    putList(0x300, 0x3000, borderless, false);
    // The window object: its screen settings (plausible sizes, never pointers) and the three list pointers at +0x140.
    std::vector<uint8_t> object(0x300, 0);
    for (size_t at = 0x6C; at < 0x134; at += 8) {
        PutU32(object, at, 3840);
        PutU32(object, at + 4, 2160);
    }
    PutU64(object, 0x140, kBase + 0x100);
    PutU64(object, 0x148, kBase + 0x200);
    PutU64(object, 0x150, kBase + 0x300);
    PutU64(object, 0x38, kBase + 0x7000);   // another pointer, to nothing like a list
    fs::SizeLists lists = fs::FindSizeLists(object.data(), object.size(), read);
    CHECK(lists.found && lists.at == 0x140 && lists.rows == 1 && Same(lists.why, "found"));
    CHECK(lists.lists[0].count == 3 && lists.lists[0].entries == 3);
    CHECK(lists.lists[1].count == 4 && lists.lists[1].entries == 8);   // each size once, whatever its refresh rates
    CHECK(lists.lists[1].sizes[0] == 1280 && lists.lists[1].sizes[1] == 720 && lists.lists[1].sizes[6] == 3840
        && lists.lists[1].sizes[7] == 2160);
    CHECK(lists.lists[2].count == 1 && lists.lists[2].sizes[0] == 3840);
    CHECK(fs::Listed(lists.lists[1], 2560, 1440) && !fs::Listed(lists.lists[1], 2227, 1253) && !fs::Listed(lists.lists[2], 2560, 1440));
    CHECK(reads > 0);

    // Truncated before the row ends: none.
    CHECK(!fs::FindSizeLists(object.data(), 0x150, read).found);
    // Two rows: none (fail closed).
    std::vector<uint8_t> twice = object;
    PutU64(twice, 0x200, kBase + 0x100);
    PutU64(twice, 0x208, kBase + 0x200);
    PutU64(twice, 0x210, kBase + 0x300);
    lists = fs::FindSizeLists(twice.data(), twice.size(), read);
    CHECK(!lists.found && lists.rows == 2 && Same(lists.why, "lists_many") && lists.lists[1].count == 0);
    // A list holding something that is no size: the row is not the lists.
    std::vector<uint8_t> saved = memory;
    PutU32(memory, 0x3000, 10);
    CHECK(Same(fs::FindSizeLists(object.data(), object.size(), read).why, "no_lists"));
    memory = saved;
    // Its end before its start, past its capacity, or not a whole entry; its entries outside readable memory.
    PutU64(memory, 0x310, kBase + 0x3000 - 16);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    PutU64(memory, 0x318, kBase + 0x3000);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    PutU64(memory, 0x310, kBase + 0x3000 + 8);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    PutU64(memory, 0x308, kBase + 0x9000);
    PutU64(memory, 0x310, kBase + 0x9010);
    PutU64(memory, 0x318, kBase + 0x9010);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    // A pointer that is null or not 8-byte aligned.
    std::vector<uint8_t> broken = object;
    PutU64(broken, 0x150, 0);
    CHECK(!fs::FindSizeLists(broken.data(), broken.size(), read).found);
    PutU64(broken, 0x150, kBase + 0x304);
    CHECK(!fs::FindSizeLists(broken.data(), broken.size(), read).found);
    CHECK(!fs::FindSizeLists(nullptr, 0x300, read).found);

    // More entries than any display lists: refused; more distinct sizes than are kept: the first kMaxListSizes.
    fs::SizeList list;
    PutU64(memory, 0x408, kBase + 0x4000);
    PutU64(memory, 0x410, kBase + 0x4000 + 16ull * (fs::kMaxListEntries + 1));
    PutU64(memory, 0x418, kBase + 0x4000 + 16ull * (fs::kMaxListEntries + 1));
    CHECK(!fs::ReadSizeList(kBase + 0x400, read, list));
    for (uint32_t index = 0; index < fs::kMaxListSizes + 6; ++index) {
        PutU32(memory, 0x4000 + 16 * index, 640 + index);
        PutU32(memory, 0x4000 + 16 * index + 4, 480);
    }
    PutU64(memory, 0x410, kBase + 0x4000 + 16ull * (fs::kMaxListSizes + 6));
    PutU64(memory, 0x418, kBase + 0x4000 + 16ull * (fs::kMaxListSizes + 6));
    CHECK(fs::ReadSizeList(kBase + 0x400, read, list) && list.count == fs::kMaxListSizes && list.entries == fs::kMaxListSizes + 6);
    CHECK(list.sizes[2 * (fs::kMaxListSizes - 1)] == 640 + fs::kMaxListSizes - 1);

    // What the engine made of an ask for 2560x1440 in full screen (it had 3840x2160), written into the wanted struct.
    fs::ScreenBlock current, wanted;
    for (int mode = 0; mode < 3; ++mode) {
        current.width[mode] = wanted.width[mode] = 3840;
        current.height[mode] = wanted.height[mode] = 2160;
    }
    current.mode = wanted.mode = 1;
    const auto judge = [&](const fs::ScreenBlock* twin) { return fs::JudgeAsk(current, twin, 1, 2560, 1440, 3840, 2160); };
    // Both at the old size: the engine kept its own (fromsoftres.3's runs, 6 Dec 23:23).
    CHECK(judge(&wanted) == fs::AskOutcome::ePutBack && Same(fs::AskOutcomeName(judge(&wanted)), "put_back"));
    wanted.width[1] = 2560;
    wanted.height[1] = 1440;
    CHECK(judge(&wanted) == fs::AskOutcome::eWaiting && Same(fs::AskOutcomeName(judge(&wanted)), "waiting"));
    current.width[1] = 2560;
    current.height[1] = 1440;
    CHECK(judge(&wanted) == fs::AskOutcome::eTaken && Same(fs::AskOutcomeName(judge(&wanted)), "taken"));
    CHECK(judge(nullptr) == fs::AskOutcome::eTaken);   // no twin to tell apart: the struct holds it
    // The ask in the current struct only (fromsoftres.3's mistake, or the engine applying it a step at a time): what
    // counts is the wanted struct, which still holds the old size.
    wanted.width[1] = 3840;
    wanted.height[1] = 2160;
    CHECK(judge(&wanted) == fs::AskOutcome::ePutBack);
    current.width[1] = wanted.width[1] = 1920;
    current.height[1] = wanted.height[1] = 1080;
    CHECK(judge(&wanted) == fs::AskOutcome::eReplaced && Same(fs::AskOutcomeName(judge(&wanted)), "replaced"));
    current.width[1] = 3840;
    current.height[1] = 2160;
    CHECK(judge(nullptr) == fs::AskOutcome::ePutBack);
    current.mode = 2;
    CHECK(judge(&wanted) == fs::AskOutcome::eModeChanged && Same(fs::AskOutcomeName(judge(&wanted)), "mode_changed"));
    current.mode = 1;
    wanted.mode = 0;
    CHECK(judge(&wanted) == fs::AskOutcome::eModeChanged);
    CHECK(fs::JudgeAsk(current, nullptr, 3, 2560, 1440, 3840, 2160) == fs::AskOutcome::eModeChanged);
}

// fromsoftres.3: the size a DLSS mode takes where the engine takes only listed sizes, and the plan that asks for it.
void TestListedModeSize()
{
    // The modes Windows lists for a 3840x2160 display at 120 Hz (Elden Ring's player, 6 Dec 2026), each size once.
    const std::vector<uint32_t> display = {640, 480, 720, 480, 720, 576, 800, 600, 1176, 664, 1024, 768, 1280, 720, 1280, 768,
        1152, 864, 1280, 800, 1360, 768, 1366, 768, 1280, 960, 1280, 1024, 1600, 900, 1440, 1080, 1600, 1024, 1680, 1050,
        1600, 1200, 1920, 1080, 1920, 1200, 1920, 1440, 2048, 1536, 2560, 1440, 2560, 1600, 3840, 2160, 4096, 2160};
    const uint32_t count = uint32_t(display.size() / 2);
    uint32_t width = 0, height = 0;
    const auto take = [&](DlssMode mode, uint32_t outputWidth, uint32_t outputHeight, const std::vector<uint32_t>& listed) {
        return ListedModeSize(mode, outputWidth, outputHeight, listed.data(), uint32_t(listed.size() / 2), width, height);
    };
    // The modes' own sizes where they are listed.
    CHECK(take(DlssMode::eQuality, 3840, 2160, display) && width == 2560 && height == 1440);
    CHECK(take(DlssMode::ePerformance, 3840, 2160, display) && width == 1920 && height == 1080);
    CHECK(take(DlssMode::eUltraPerformance, 3840, 2160, display) && width == 1280 && height == 720);
    CHECK(take(DlssMode::eDlaa, 3840, 2160, display) && width == 3840 && height == 2160);
    // Balanced's 2227x1253 is not listed and no listed size is DLSS's Balanced: the nearest scale of the window's shape.
    CHECK(take(DlssMode::eBalanced, 3840, 2160, display) && width == 2560 && height == 1440);
    CHECK(DlssQualityFor(width, height, 3840, 2160) == DlssQuality::eQuality);
    // Without 1280x720: Ultra Performance takes 1366x768 (the window's shape within 0.1 %), not 1360x768 nor 1176x664.
    std::vector<uint32_t> no720;
    for (uint32_t index = 0; index < count; ++index)
        if (display[2 * index] != 1280 || display[2 * index + 1] != 720) {
            no720.push_back(display[2 * index]);
            no720.push_back(display[2 * index + 1]);
        }
    CHECK(take(DlssMode::eUltraPerformance, 3840, 2160, no720) && width == 1366 && height == 768);
    // A 2560x1440 window: Quality's 1707x960 is not listed; 1600x900 is DLSS's Quality there.
    CHECK(take(DlssMode::eQuality, 2560, 1440, display) && width == 1600 && height == 900);
    // Nothing listed DLSS upscales from (only the window's own size, or none): the mode's size, false.
    const std::vector<uint32_t> desktop = {3840, 2160};
    CHECK(!take(DlssMode::eQuality, 3840, 2160, desktop) && width == 2560 && height == 1440);
    CHECK(!take(DlssMode::ePerformance, 3840, 2160, {}) && width == 1920 && height == 1080);
    CHECK(!take(DlssMode::eDlaa, 3840, 2160, {2560, 1440}) && width == 3840 && height == 2160);
    CHECK(!ListedModeSize(DlssMode::eGame, 3840, 2160, display.data(), count, width, height));

    // The plan: the engine is asked for the listed size, and the game at it is at the mode.
    ResolutionInputs in;
    in.mode = DlssMode::eBalanced;
    in.scaledOutput = true;
    in.dlss = true;
    in.atWindow = true;
    in.engine = true;
    in.windowWidth = in.gameWidth = 3840;
    in.windowHeight = in.gameHeight = 2160;
    in.listed = display.data();
    in.listedCount = count;
    ResolutionStep step = PlanResolution(in);
    CHECK(step.ask && Same(step.why, "asking") && step.width == 2560 && step.height == 1440);
    in.askedMode = DlssMode::eBalanced;
    in.askedWidth = 2560;
    in.askedHeight = 1440;
    in.asks = 1;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "asked"));
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    // Not ready yet: the window's size (DLAA's), listed.
    in.ready = false;
    step = PlanResolution(in);
    CHECK(step.ask && step.mode == DlssMode::eDlaa && step.width == 3840 && step.height == 2160);
    // No list: the mode's own size, as before.
    in.ready = true;
    in.listed = nullptr;
    in.listedCount = 0;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    in.askedMode = DlssMode::eGame;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 2227 && step.height == 1253);
}

// d3d12dlss.1: a DirectX 12 chain on the DLSS-G seat at its display's size while the game renders smaller.
void TestPlanOutput()
{
    struct Rect { int32_t left, top, right, bottom; };
    struct Point { int32_t x, y; };
    PresentGeometry geo{1280, 720, 1920, 1080};
    Rect left{}, right{};
    CHECK(geo.Map(Rect{0, 0, 201, 720}, left));
    CHECK(geo.Map(Rect{201, 0, 1280, 720}, right));
    CHECK(left.right == right.left && left.bottom == 1080 && right.right == 1920);
    CHECK(!geo.Map(Rect{-1, 0, 2, 2}, left) && !geo.Map(Rect{0, 0, 1281, 1}, left));
    CHECK(!geo.Map(Rect{1, 1, 1, 2}, left) && !geo.Map(Rect{1, 2, 2, 1}, left));
    Point delta{};
    CHECK(geo.Scroll(Rect{0, 0, 1280, 710}, Point{0, -10}, left, delta));
    CHECK(delta.x == 0 && delta.y == -15 && left.bottom == 1065);
    CHECK(!geo.Scroll(Rect{0, 0, 1280, 710}, Point{0, -11}, left, delta));
    CHECK(!geo.Scroll(Rect{0, 0, 40, 50}, Point{INT32_MIN, 0}, left, delta));
    geo = {1280, 720, 1280, 720};
    CHECK(geo.Map(Rect{9, 23, 50, 55}, right) && right.left == 9 && right.top == 23 && right.right == 50 && right.bottom == 55);
    geo.width = 0;
    CHECK(!geo.Map(Rect{0, 0, 1, 1}, left));

    // The proxy only submits work on the creation queue. No queues means ResizeBuffers.
    const uint32_t nodes[] = {0, 1, 2};
    unsigned checked = 0;
    const auto same = [&](uint32_t) { ++checked; return true; };
    CHECK(KeepsPresentationQueue(0, 16, nullptr, false, same));
    CHECK(!KeepsPresentationQueue(2, 16, nodes, false, same));
    CHECK(!KeepsPresentationQueue(0, 16, nullptr, true, same));
    CHECK(!KeepsPresentationQueue(17, 16, nodes, true, same));
    CHECK(checked == 0);
    CHECK(KeepsPresentationQueue(2, 16, nodes, true, same) && checked == 2);
    CHECK(!KeepsPresentationQueue(3, 16, nodes, true, same));
    CHECK(!KeepsPresentationQueue(3, 16, nullptr, true, [](uint32_t i) { return i != 2; }));
    CHECK(!KeepsPresentationQueue(1, 16, nodes, true, [](uint32_t) { return false; }));
    CHECK(KeepsPresentationQueue(16, 16, nullptr, true, same));

    struct Size { uint32_t width, height; };
    // The four modes' sizes on a 4K display: the chain at the display's size.
    const Size modes[] = {{2560, 1440}, {2227, 1253}, {1920, 1080}, {1280, 720}};
    for (const Size& game : modes) {
        const OutputPlan plan = PlanOutput(true, game.width, game.height, 3840, 2160);
        CHECK(plan.scaled && plan.width == 3840 && plan.height == 2160);
    }
    CHECK(PlanOutput(true, 1707, 960, 2560, 1440).scaled);   // Quality on a 1440p display
    // The display's own size (DLAA), larger, another shape, too small, unknown: the game's size, as before.
    const Size kept[] = {{3840, 2160}, {5120, 2880}, {2560, 1080}, {1024, 576}, {0, 0}};
    for (const Size& game : kept) {
        const OutputPlan plan = PlanOutput(true, game.width, game.height, 3840, 2160);
        CHECK(!plan.scaled && plan.width == game.width && plan.height == game.height);
    }
    OutputPlan plan = PlanOutput(true, 2560, 1440, 0, 0);
    CHECK(!plan.scaled && plan.width == 2560 && plan.height == 1440);
    // Not allowed (ScaleOutput off, no DLSS, a game window with a caption): the game's size.
    plan = PlanOutput(false, 2560, 1440, 3840, 2160);
    CHECK(!plan.scaled && plan.width == 2560 && plan.height == 1440);
    CHECK(Settings{}.scaleOutput);

    // The menu for such a chain: what to set the game to, then applied.
    ResolutionInputs in;
    in.mode = DlssMode::eQuality;
    CHECK(Same(PlanResolution(in).why, "d3d12_dlaa_only"));
    in.scaledOutput = true;
    in.dlss = true;
    in.atWindow = true;
    in.windowWidth = in.gameWidth = 3840;
    in.windowHeight = in.gameHeight = 2160;
    ResolutionStep step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "game_sets_resolution") && step.width == 2560 && step.height == 1440);
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    in.mode = DlssMode::ePerformance;
    step = PlanResolution(in);
    CHECK(Same(step.why, "game_sets_resolution") && step.width == 1920 && step.height == 1080);
    in.mode = DlssMode::eQuality;
    in.ready = false;   // until the vectors are proven: the window's size (DLAA's), as for every game the mod does not set
    step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "game_sets_resolution") && step.mode == DlssMode::eDlaa && step.width == 3840);
    in.ready = true;
    in.dlss = false;
    CHECK(Same(PlanResolution(in).why, "dlss_off"));
}

// optiinput.6: steady presents before Unity's camera is changed. The Forest's quit: 17 ms frames, then 83 ms ones.
void TestPresentPace()
{
    PresentPace pace;
    CHECK(pace.SteadyMs(1000) == 0);
    uint64_t now = 1000;
    for (int i = 0; i < 200; ++i, now += 17) pace.Present(now);
    now -= 17;
    CHECK(Close(pace.UsualMs(), 17.0, 0.5));
    CHECK(pace.SteadyMs(now) >= kUnitySteadyMs);
    // Frames stretch to 83 ms: each one starts the count again, and the usual interval stays.
    for (int i = 0; i < 12; ++i) {
        now += 83;
        pace.Present(now);
        CHECK(pace.SteadyMs(now) == 0);
    }
    CHECK(Close(pace.UsualMs(), 17.0, 0.5));
    // No present at all for longer than a hitch: not steady either.
    CHECK(pace.SteadyMs(now + 200) == 0);
    // Frames back at 17 ms: steady again once kUnitySteadyMs have passed since the last slow one.
    const uint64_t hitch = now;
    for (now = hitch + 17; now - hitch < kUnitySteadyMs; now += 17) pace.Present(now);
    now -= 17;
    CHECK(pace.SteadyMs(now) < kUnitySteadyMs);
    now += 17;
    pace.Present(now);
    CHECK(pace.SteadyMs(now) >= kUnitySteadyMs);
    // A slow game (40 ms frames) is steady at its own pace; the hitch limit is three of its usual frames.
    PresentPace slow;
    for (now = 5000; now < 5000 + 4000; now += 40) slow.Present(now);
    now -= 40;
    CHECK(slow.SteadyMs(now) >= kUnitySteadyMs);
    now += 110;
    slow.Present(now);
    CHECK(slow.SteadyMs(now) >= kUnitySteadyMs);
    now += 200;
    slow.Present(now);
    CHECK(slow.SteadyMs(now) == 0);
    // A clock that went back starts again.
    slow.Present(100);
    CHECK(slow.SteadyMs(100) == 0);

    // The scene event is not asked on while frames are not steady; asked off whatever they do.
    SceneEventInputs in;
    in.wanted = true;
    in.nowMs = 10000;
    in.steadyMs = kUnitySteadyMs - 1;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.steadyMs = kUnitySteadyMs;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    in.asked = true;
    in.lastAskMs = 1000;
    in.steadyMs = 0;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.wanted = false;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOff);
}

// The scene event on the game's main camera: when it is asked on, asked again, and asked off.
void TestSceneEvent()
{
    SceneEventInputs in;
    // Not wanted and never asked: nothing.
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // Wanted: asked on at once.
    in.wanted = true;
    in.nowMs = 10000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    // An ask on its way: nothing until the main thread took it.
    in.busy = true;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.busy = false;
    // Asked at 10 s; events come: never asked again while they do.
    in.asked = true;
    in.lastAskMs = 10000;
    in.lastEventMs = 11900;
    in.nowMs = 13000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.nowMs = 13899;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // They stop (a new scene, a new main camera): asked again once the wait has passed since the last one.
    in.nowMs = 13900;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    // None ever came: the wait counts from the ask.
    in.lastEventMs = 0;
    in.nowMs = 11999;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.nowMs = 12000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    // A clock that went back is no reason to ask.
    in.nowMs = 5000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // Not wanted any more (the game's own resolution picked, DLSS off): asked off once, then nothing.
    in.wanted = false;
    in.nowMs = 20000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOff);
    in.asked = false;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // Off is not asked while an ask is on its way either.
    in.asked = true;
    in.busy = true;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);

    // The wait: doubles after each ask that brought no event, up to the cap, and starts again once events come.
    CHECK(NextSceneWait(kSceneAskMs, false) == 2 * kSceneAskMs);
    CHECK(NextSceneWait(2 * kSceneAskMs, false) == 4 * kSceneAskMs);
    CHECK(NextSceneWait(kSceneAskMaxMs, false) == kSceneAskMaxMs);
    CHECK(NextSceneWait(kSceneAskMaxMs / 2 + 1, false) == kSceneAskMaxMs);
    CHECK(NextSceneWait(kSceneAskMaxMs, true) == kSceneAskMs);
    CHECK(NextSceneWait(0, false) == kSceneAskMs);
    // A wait of the cap is passed after the cap.
    in = SceneEventInputs{};
    in.wanted = in.asked = true;
    in.lastAskMs = 1000;
    in.waitMs = kSceneAskMaxMs;
    in.nowMs = 1000 + kSceneAskMaxMs - 1;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.nowMs = 1000 + kSceneAskMaxMs;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
}

void TestDlssQuality()
{
    CHECK(DlssQualityFor(1920, 1080, 1920, 1080) == DlssQuality::eDlaa);
    CHECK(DlssQualityFor(2560, 1440, 3840, 2160) == DlssQuality::eQuality);            // 0.667
    CHECK(DlssQualityFor(1280, 720, 1920, 1080) == DlssQuality::eQuality);
    CHECK(DlssQualityFor(3456, 1944, 3840, 2160) == DlssQuality::eQuality);            // 0.9: quality's range reaches up
    CHECK(DlssQualityFor(2227, 1253, 3840, 2160) == DlssQuality::eBalanced);           // 0.58
    CHECK(DlssQualityFor(1920, 1080, 3840, 2160) == DlssQuality::ePerformance);        // 0.5
    CHECK(DlssQualityFor(1280, 720, 3840, 2160) == DlssQuality::eUltraPerformance);    // 0.333
    CHECK(DlssQualityFor(960, 540, 3840, 2160) == DlssQuality::eNone);                 // 0.25: below every mode
    CHECK(DlssQualityFor(3840, 2160, 1920, 1080) == DlssQuality::eNone);               // never shrinks
    CHECK(DlssQualityFor(1920, 1200, 1920, 1080) == DlssQuality::eNone);
    CHECK(DlssQualityFor(1280, 720, 2560, 1600) == DlssQuality::eNone);                // 0.5 by 0.45: not one scale
    CHECK(DlssQualityFor(1280, 720, 2560, 1448) == DlssQuality::ePerformance);         // within two percent
    CHECK(DlssQualityFor(0, 720, 1280, 720) == DlssQuality::eNone);
    CHECK(DlssQualityFor(1280, 720, 0, 0) == DlssQuality::eNone);

    CHECK(Same(DlssQualityName(DlssQuality::eNone), "none"));
    CHECK(Same(DlssQualityName(DlssQuality::eDlaa), "dlaa"));
    CHECK(Same(DlssQualityName(DlssQuality::eQuality), "quality"));
    CHECK(Same(DlssQualityName(DlssQuality::eBalanced), "balanced"));
    CHECK(Same(DlssQualityName(DlssQuality::ePerformance), "performance"));
    CHECK(Same(DlssQualityName(DlssQuality::eUltraPerformance), "ultra_performance"));

    const Settings defaults;
    CHECK(defaults.dlss && defaults.jitter && !defaults.dlssAnyMotion && !defaults.jitterFlipX && !defaults.jitterFlipY);
}

void TestJitter()
{
    CHECK(Close(Halton(1, 2), 0.5) && Close(Halton(2, 2), 0.25) && Close(Halton(3, 2), 0.75) && Close(Halton(4, 2), 0.125));
    CHECK(Close(Halton(1, 3), 1.0 / 3.0) && Close(Halton(2, 3), 2.0 / 3.0) && Close(Halton(3, 3), 1.0 / 9.0));
    CHECK(Halton(0, 2) == 0.0f && Halton(5, 1) == 0.0f && Halton(5, 0) == 0.0f);

    CHECK(JitterPhases(1920, 1920) == 8);
    CHECK(JitterPhases(2560, 3840) == 18);      // 8 x 1.5 x 1.5
    CHECK(JitterPhases(1920, 3840) == 32);
    CHECK(JitterPhases(1280, 3840) == 72);
    CHECK(JitterPhases(640, 3840) == 96);       // capped
    CHECK(JitterPhases(0, 3840) == 8 && JitterPhases(1920, 0) == 8);

    // Inside the pixel, a new offset every frame, the same sequence again after its phases, centred on the pixel.
    const uint32_t phases = 32;
    double sumX = 0.0, sumY = 0.0;
    bool inside = true, repeats = true, moves = true;
    for (uint64_t frame = 0; frame < phases; ++frame)
    {
        const JitterOffset offset = JitterAt(frame, phases);
        inside = inside && offset.x > -0.5f && offset.x < 0.5f && offset.y > -0.5f && offset.y < 0.5f;
        sumX += offset.x;
        sumY += offset.y;
        const JitterOffset again = JitterAt(frame + phases, phases);
        repeats = repeats && again.x == offset.x && again.y == offset.y;
        const JitterOffset next = JitterAt(frame + 1, phases);
        moves = moves && (next.x != offset.x || next.y != offset.y);
    }
    CHECK(inside);
    CHECK(repeats);
    CHECK(moves);
    CHECK(std::fabs(sumX / phases) < 0.05 && std::fabs(sumY / phases) < 0.05);
    CHECK(Close(JitterAt(0, 8).x, 0.0) && Close(JitterAt(0, 8).y, 1.0 / 3.0 - 0.5));
    CHECK(Close(JitterAt(5, 0).x, 0.0) && Close(JitterAt(5, 0).y, 1.0 / 3.0 - 0.5));   // no phases: one offset
}

DlssInputs GoodDlss(uint32_t renderWidth = 1920, uint32_t renderHeight = 1080, uint32_t outputWidth = 1920,
    uint32_t outputHeight = 1080)
{
    DlssInputs in;
    in.asked = in.ready = in.depth = in.motion = in.formatOk = true;
    in.feedWidth = in.inputWidth = renderWidth;
    in.feedHeight = in.inputHeight = renderHeight;
    in.outputWidth = outputWidth;
    in.outputHeight = outputHeight;
    return in;
}

void WarmUp(DlssGate& gate, const DlssInputs& in)
{
    for (uint32_t frame = 0; frame < kDlssWarmFrames; ++frame) gate.Update(in);
}

void TestDlssGateGameTaa()
{
    // The game's own anti-aliasing ran on the frame (alpha.32): DLSS waits, and says it waits on that alone; with the
    // pass left out it warms up and runs. Anything else missing comes first.
    DlssGate gate;
    DlssInputs in = GoodDlss();
    in.taaKept = true;
    DlssStep step = gate.Update(in);
    CHECK(!step.evaluate && Same(step.why, "game_taa_kept") && gate.WaitsOnGameTaa() && !gate.Running());
    in.motion = false;
    step = gate.Update(in);
    CHECK(Same(step.why, "no_proven_motion") && !gate.WaitsOnGameTaa());
    in.motion = true;
    in.taaKept = false;
    WarmUp(gate, in);
    CHECK(gate.Running() && !gate.WaitsOnGameTaa());
    in.taaKept = true;
    step = gate.Update(in);
    CHECK(!step.evaluate && !gate.Running() && gate.WaitsOnGameTaa());

    gate.Stop();
    CHECK(!gate.WaitsOnGameTaa() && !gate.Running());
    in.taaKept = false;
    WarmUp(gate, in);
    gate.Skipped();
    CHECK(!gate.Running() && gate.WaitsOnGameTaa());
    step = gate.Update(in);
    CHECK(step.evaluate && step.reset);
    gate.Skipped();
    in.motion = false;
    CHECK(!gate.Update(in).evaluate && !gate.WaitsOnGameTaa());

    // The warm-up asks for the pass to stay left out (taawarm.1), so a game whose pass comes back the frame after
    // nothing asks for it out warms up and runs. Before, it was kept on every other frame and DLSS never ran.
    DlssGate loop;
    DlssInputs frame = GoodDlss();
    bool askedOut = false, ran = false;
    uint32_t ranFrom = 0;
    for (uint32_t number = 1; number <= 4 * kDlssWarmFrames; ++number) {
        frame.taaKept = !askedOut;   // the feed's SetGameEffects for this frame came from the frame before
        step = loop.Update(frame);
        if (step.evaluate && !ran) {
            ran = true;
            ranFrom = number;
        }
        CHECK(!ran || step.evaluate);   // once it runs it keeps running
        askedOut = loop.Running() || loop.WaitsOnGameTaa();
    }
    CHECK(ran && ranFrom == kDlssWarmFrames + 1);
    // A warm-up frame asks for it out; one held back by anything but the pass does not.
    DlssGate warm;
    frame.taaKept = false;
    step = warm.Update(frame);
    CHECK(Same(step.why, "warming") && warm.WaitsOnGameTaa() && !warm.Running());
    frame.mixedJitter = true;
    step = warm.Update(frame);
    CHECK(Same(step.why, "mixed_jitter") && !warm.WaitsOnGameTaa());
}

void TestDynamicHistory()
{
    DlssGate gate;
    DlssInputs in = GoodDlss(1280, 720, 1920, 1080);
    in.range = {960, 540, 1344, 756};
    in.rangeQuality = DlssQuality::eQuality;
    for (unsigned frame = 1; frame <= 3 * kDlssWarmFrames; ++frame) {
        in.feedWidth = in.inputWidth = frame % 2 ? 1280 : 1024;
        in.feedHeight = in.inputHeight = frame % 2 ? 720 : 576;
        const auto step = gate.Update(in);
        CHECK(step.quality == DlssQuality::eQuality);
        CHECK(step.evaluate == (frame >= kDlssWarmFrames));
        CHECK(step.reset == (frame == kDlssWarmFrames));
    }
    in.feedWidth = in.inputWidth = 1440;
    in.feedHeight = in.inputHeight = 810;
    CHECK(gate.Update(in).state == DlssState::eUnsupported);
    CHECK(!gate.Running());
    in.feedWidth = in.inputWidth = 1280;
    in.feedHeight = in.inputHeight = 720;
    WarmUp(gate, in);
    in.outputWidth = 2560;
    in.outputHeight = 1440;
    CHECK(!gate.Update(in).evaluate);
    CHECK(ContainsRegion(2048, 1024, 768, 304, 1280, 720));
    CHECK(!ContainsRegion(2048, 1024, 769, 304, 1280, 720));
    CHECK(!ContainsRegion(2048, 1024, UINT32_MAX, 0, 16, 10));
    CHECK(!ContainsRegion(2048, 1024, 0, 16, 2048, UINT32_MAX));
}

// globalfix.1: a running DLSS rides through up to kDlssHoldFrames frames in a row without depth or proven vectors,
// held (not evaluated) with its history kept; one more, or other sizes, stop it as before. Nothing is held before a
// run, and a stop or a halt starts the count again.
void TestDlssGateHold()
{
    const DlssInputs good = GoodDlss(1280, 720, 1920, 1080);
    DlssInputs noDepth = good, noMotion = good;
    noDepth.depth = false;
    noMotion.motion = false;

    // One missed frame: held, then on with no reset and no warm-up.
    DlssGate gate;
    WarmUp(gate, good);
    CHECK(gate.Running() && gate.Holds() == 0u);
    DlssStep step = gate.Update(noDepth);
    CHECK(step.state == DlssState::eRunning && !step.evaluate && !step.reset && Same(step.why, "held_no_depth"));
    CHECK(step.quality == DlssQuality::eQuality && gate.Running() && gate.Held() == 1u && gate.Holds() == 1u);
    step = gate.Update(good);
    CHECK(step.state == DlssState::eRunning && step.evaluate && !step.reset && gate.Held() == 0u);

    // A moved depth target: kDepthVanishFrames without depth, then a frame or two without vectors, held as one streak.
    for (uint32_t frame = 0; frame < kDepthVanishFrames; ++frame) CHECK(!gate.Update(noDepth).evaluate);
    step = gate.Update(noMotion);
    CHECK(step.state == DlssState::eRunning && Same(step.why, "held_no_proven_motion"));
    CHECK(gate.Held() == kDepthVanishFrames + 1);
    step = gate.Update(good);
    CHECK(step.evaluate && !step.reset);
    CHECK(gate.Holds() == 1u + kDepthVanishFrames + 1u);

    // One frame past the hold: the run stops, with the reason as before, and warms up and resets again.
    for (uint32_t frame = 0; frame < kDlssHoldFrames; ++frame) CHECK(gate.Update(noDepth).state == DlssState::eRunning);
    step = gate.Update(noDepth);
    CHECK(step.state == DlssState::eWaitingDepth && Same(step.why, "no_depth") && !gate.Running() && gate.Held() == 0u);
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!gate.Update(good).evaluate);
    step = gate.Update(good);
    CHECK(step.evaluate && step.reset);

    // Other sizes while depth is missing: stopped at once.
    DlssInputs resized = noDepth;
    resized.inputWidth = resized.feedWidth = 960;
    resized.inputHeight = resized.feedHeight = 540;
    step = gate.Update(resized);
    CHECK(step.state == DlssState::eWaitingDepth && !gate.Running());

    // Nothing to hold before a run: the warm-up starts again.
    DlssGate cold;
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) cold.Update(good);
    step = cold.Update(noMotion);
    CHECK(step.state == DlssState::eWaitingMotion && cold.Holds() == 0u);
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!cold.Update(good).evaluate);
    CHECK(cold.Update(good).reset);

    // Stop (a failed evaluation) ends a hold streak: the next miss is held from the start of a new run only.
    DlssGate stopped;
    WarmUp(stopped, good);
    stopped.Update(noDepth);
    CHECK(stopped.Held() == 1u);
    stopped.Stop();
    CHECK(stopped.Held() == 0u && !stopped.Running());
    CHECK(stopped.Update(noDepth).state == DlssState::eWaitingDepth);

    // Switched off or unavailable is never held.
    DlssGate off;
    WarmUp(off, good);
    DlssInputs switched = noDepth;
    switched.asked = false;
    CHECK(off.Update(switched).state == DlssState::eOff && !off.Running());
}

void TestDlssGate()
{
    // Good frames in a row: the last of the warm-up is evaluated, with a reset, and those after it without one.
    DlssGate gate;
    const DlssInputs good = GoodDlss();
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame)
    {
        const DlssStep warming = gate.Update(good);
        CHECK(warming.state == DlssState::eWarming && !warming.evaluate && !warming.reset && Same(warming.why, "warming"));
        CHECK(warming.quality == DlssQuality::eDlaa && !gate.Running());
    }
    DlssStep step = gate.Update(good);
    CHECK(step.state == DlssState::eRunning && step.evaluate && step.reset && step.quality == DlssQuality::eDlaa);
    CHECK(Same(step.why, "") && gate.Running());
    step = gate.Update(good);
    CHECK(step.state == DlssState::eRunning && step.evaluate && !step.reset);

    // Each thing that can be missing ends the run with its own reason; the run after it warms up and resets again.
    // Missing depth or vectors are held for kDlssHoldFrames frames first (globalfix.1, TestDlssGateHold).
    struct Case
    {
        void (*spoil)(DlssInputs&);
        DlssState state;
        const char* why;
        bool held;
    };
    const Case cases[] = {
        { [](DlssInputs& in) { in.asked = false; }, DlssState::eOff, "switched_off", false },
        { [](DlssInputs& in) { in.ready = false; }, DlssState::eUnavailable, "not_ready", false },
        { [](DlssInputs& in) { in.depth = false; }, DlssState::eWaitingDepth, "no_depth", true },
        { [](DlssInputs& in) { in.motion = false; }, DlssState::eWaitingMotion, "no_proven_motion", true },
        { [](DlssInputs& in) { in.outputWidth = 960; }, DlssState::eUnsupported, "scale", false },
        { [](DlssInputs& in) { in.formatOk = false; }, DlssState::eUnsupported, "format", false },
        { [](DlssInputs& in) { in.feedWidth = 1280; }, DlssState::eUnsupported, "depth_size", false },
        { [](DlssInputs& in) { in.mixedJitter = true; }, DlssState::eWarming, "mixed_jitter", false },
        { [](DlssInputs& in) { in.taaKept = true; }, DlssState::eWarming, "game_taa_kept", false },
    };
    for (const Case& entry : cases)
    {
        DlssGate fresh;
        WarmUp(fresh, good);
        CHECK(fresh.Running());
        DlssInputs bad = good;
        entry.spoil(bad);
        for (uint32_t frame = 0; entry.held && frame < kDlssHoldFrames; ++frame) {
            const DlssStep held = fresh.Update(bad);
            CHECK(held.state == DlssState::eRunning && !held.evaluate && !held.reset && fresh.Running());
        }
        const DlssStep stopped = fresh.Update(bad);
        CHECK(stopped.state == entry.state && !stopped.evaluate && !stopped.reset && Same(stopped.why, entry.why));
        CHECK(!fresh.Running());
        for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!fresh.Update(good).evaluate);
        const DlssStep again = fresh.Update(good);
        CHECK(again.evaluate && again.reset);
    }

    // Another size is another run: it warms up from its first frame. So does the run after Stop.
    DlssGate sized;
    WarmUp(sized, good);
    CHECK(sized.Running());
    const DlssInputs upscaled = GoodDlss(1280, 720, 1920, 1080);
    step = sized.Update(upscaled);
    CHECK(step.state == DlssState::eWarming && !step.evaluate && step.quality == DlssQuality::eQuality && !sized.Running());
    for (uint32_t frame = 2; frame < kDlssWarmFrames; ++frame) CHECK(!sized.Update(upscaled).evaluate);
    step = sized.Update(upscaled);
    CHECK(step.evaluate && step.reset && step.quality == DlssQuality::eQuality);
    sized.Stop();
    CHECK(!sized.Running());
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!sized.Update(upscaled).evaluate);
    CHECK(sized.Update(upscaled).reset);

    // Jitter is given up once a running DLSS was stopped kDlssMixedStops times by a frame drawn with two offsets.
    // Such a frame while nothing runs is not counted.
    DlssGate mixed;
    DlssInputs torn = good;
    torn.mixedJitter = true;
    mixed.Update(torn);
    CHECK(mixed.JitterAllowed() && mixed.MixedStops() == 0);
    for (uint32_t stop = 1; stop <= kDlssMixedStops; ++stop)
    {
        CHECK(mixed.JitterAllowed());
        WarmUp(mixed, good);
        CHECK(mixed.Running());
        mixed.Update(torn);
        CHECK(mixed.MixedStops() == stop);
        mixed.Update(torn);
        CHECK(mixed.MixedStops() == stop);
    }
    CHECK(!mixed.JitterAllowed());
    WarmUp(mixed, good);
    CHECK(mixed.Running());   // DLSS itself goes on

    CHECK(Same(DlssStateName(DlssState::eOff), "off"));
    CHECK(Same(DlssStateName(DlssState::eUnavailable), "unavailable"));
    CHECK(Same(DlssStateName(DlssState::eWaitingDepth), "waiting_depth"));
    CHECK(Same(DlssStateName(DlssState::eWaitingMotion), "waiting_motion"));
    CHECK(Same(DlssStateName(DlssState::eUnsupported), "unsupported"));
    CHECK(Same(DlssStateName(DlssState::eWarming), "warming"));
    CHECK(Same(DlssStateName(DlssState::eRunning), "running"));
}
}

EffectRead Read(uintptr_t id, uint32_t width, uint32_t height, DXGI_FORMAT format, bool drawn, bool before = false)
{
    EffectRead read;
    read.id = id;
    read.width = width;
    read.height = height;
    read.format = format;
    read.drawn = drawn;
    read.drawnBefore = before;
    return read;
}

EffectWrite Write(uintptr_t id, uint32_t width, uint32_t height, DXGI_FORMAT format)
{
    EffectWrite write;
    write.id = id;
    write.width = width;
    write.height = height;
    write.format = format;
    return write;
}

// Subnautica's frame (census, 10 Nov): the blur's passes, its anti-aliasing, and the passes around them that read
// the vectors or what was made from them.
void TestGameEffects()
{
    constexpr uint32_t w = 3840, h = 2160;
    constexpr DXGI_FORMAT half4 = DXGI_FORMAT_R16G16B16A16_TYPELESS;
    EffectRead vectors = Read(163, w, h, DXGI_FORMAT_R16G16_TYPELESS, true);
    vectors.vectors = true;
    const EffectRead depth = Read(145, w, h, DXGI_FORMAT_R32G8X24_TYPELESS, true);

    // The blur's first pass: vectors and depth into a packed image. No picture: what it writes is made from them.
    {
        const EffectRead reads[] = {vectors, depth};
        const EffectWrite writes[] = {Write(186, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS)};
        const EffectVerdict verdict = JudgeEffect(reads, 2, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eNone && verdict.makesFromVectors);
    }
    // Its tile passes read only what was made from the vectors.
    {
        EffectRead packed = Read(186, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS, true);
        packed.made = true;
        const EffectRead reads[] = {packed, depth};
        const EffectWrite writes[] = {Write(187, 1920, 1080, DXGI_FORMAT_R16G16_TYPELESS)};
        const EffectVerdict verdict = JudgeEffect(reads, 2, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eNone && verdict.makesFromVectors);
    }
    // Its last pass: the picture, the packed image and the 34x19 tiles into the scene's picture.
    EffectRead picture = Read(151, w, h, half4, true);
    EffectRead packed = Read(186, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS, true);
    packed.made = true;
    EffectRead tiles = Read(190, 34, 19, DXGI_FORMAT_R16G16_TYPELESS, true);
    tiles.made = true;
    {
        const EffectRead reads[] = {picture, packed, tiles};
        const EffectWrite writes[] = {Write(136, w, h, half4)};
        const EffectVerdict verdict = JudgeEffect(reads, 3, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eMotionBlur && verdict.picture == 0 && !verdict.makesFromVectors);
        // Not into the picture it reads.
        const EffectWrite same[] = {Write(151, w, h, half4)};
        CHECK(JudgeEffect(reads, 3, same, 1, w, h).effect == GameEffect::eNone);
        // Not with the history of a temporal pass among its reads.
        const EffectRead withHistory[] = {picture, packed, tiles, Read(153, w, h, half4, false, true)};
        CHECK(JudgeEffect(withHistory, 4, writes, 1, w, h).effect == GameEffect::eNone);
        // Not without the tiles: a pass that only reads a full-size image made from the vectors.
        const EffectRead noTiles[] = {picture, packed};
        CHECK(JudgeEffect(noTiles, 2, writes, 1, w, h).effect == GameEffect::eNone);
        // A bloom level of an eighth is no tile buffer.
        EffectRead eighth = Read(157, 480, 270, half4, true);
        eighth.made = true;
        const EffectRead bloom[] = {picture, packed, eighth};
        CHECK(JudgeEffect(bloom, 3, writes, 1, w, h).effect == GameEffect::eNone);
        // Two pictures of this frame: which one the pass shows is not known.
        const EffectRead two[] = {picture, packed, tiles, Read(193, w, h, half4, true)};
        CHECK(JudgeEffect(two, 4, writes, 1, w, h).effect == GameEffect::eNone);
        // Into a smaller or a two-channel target: no picture of the scene.
        const EffectWrite small[] = {Write(155, 1920, 1080, half4)};
        CHECK(JudgeEffect(reads, 3, small, 1, w, h).effect == GameEffect::eNone);
        const EffectWrite pair[] = {Write(155, w, h, DXGI_FORMAT_R16G16_TYPELESS)};
        CHECK(JudgeEffect(reads, 3, pair, 1, w, h).effect == GameEffect::eNone);
    }
    // The anti-aliasing: depth, vectors, this frame's picture and the history, into the picture and the next history.
    const EffectRead current = Read(193, w, h, half4, true);
    const EffectRead history = Read(153, w, h, half4, false, true);
    const EffectRead shadow = Read(147, w, h, DXGI_FORMAT_R32G8X24_TYPELESS, true);
    {
        const EffectRead reads[] = {depth, vectors, current, history, shadow};
        const EffectWrite writes[] = {Write(151, w, h, half4), Write(194, w, h, half4)};
        const EffectVerdict verdict = JudgeEffect(reads, 5, writes, 2, w, h);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 2 && verdict.histories == 1);
        // A history drawn this frame already is this frame's picture: two of them, nothing decided.
        const EffectRead redrawn[] = {depth, vectors, current, Read(153, w, h, half4, true, true)};
        CHECK(JudgeEffect(redrawn, 4, writes, 2, w, h).effect == GameEffect::eNone);
        // Without the vectors themselves (only what was made from them) it is not the anti-aliasing.
        EffectRead madeOnly = packed;
        const EffectRead indirect[] = {depth, madeOnly, current, history};
        CHECK(JudgeEffect(indirect, 4, writes, 2, w, h).effect == GameEffect::eNone);
    }
    // Depth of field's circle of confusion: reads the vectors and the leftovers of the anti-aliasing pass, writes R8.
    {
        const EffectRead reads[] = {depth, vectors, current, history, shadow};
        const EffectWrite writes[] = {Write(196, w, h, DXGI_FORMAT_R8_TYPELESS)};
        const EffectVerdict verdict = JudgeEffect(reads, 5, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eNone && !verdict.makesFromVectors);
    }
    // The final grading pass: the picture, depth of field's half-size image, the circle of confusion made from the
    // vectors, bloom: no tiles, no vectors themselves.
    {
        EffectRead confusion = Read(197, w, h, DXGI_FORMAT_R8_TYPELESS, true);
        confusion.made = true;
        const EffectRead reads[] = {Read(151, w, h, half4, true), Read(155, 1920, 1080, half4, true), confusion,
            Read(126, 960, 540, half4, true)};
        const EffectWrite writes[] = {Write(167, w, h, half4)};
        CHECK(JudgeEffect(reads, 4, writes, 1, w, h).effect == GameEffect::eNone);
    }
    // No scene size known yet: nothing.
    {
        const EffectRead reads[] = {picture, packed, tiles};
        const EffectWrite writes[] = {Write(136, w, h, half4)};
        CHECK(JudgeEffect(reads, 3, writes, 1, 0, 0).effect == GameEffect::eNone);
    }
    CHECK(PictureFormat(DXGI_FORMAT_R11G11B10_FLOAT) && PictureFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB));
    CHECK(!PictureFormat(DXGI_FORMAT_R16G16_FLOAT) && !PictureFormat(DXGI_FORMAT_R8_UNORM) && !PictureFormat(DXGI_FORMAT_R32_FLOAT));
    CHECK(Same(GameEffectName(GameEffect::eMotionBlur), "motion_blur") && Same(GameEffectName(GameEffect::eTemporalAa), "temporal_aa"));
    const Settings defaults;
    CHECK(!defaults.gameMotionBlur && !defaults.gameTaa);
}

// Unreal Engine 4's compute anti-aliasing (STAR WARS Jedi: Fallen Order, alpha.23 trace): every scene texture bound to
// the pass, several pictures drawn this frame, the history drawn by the previous frame, outputs through UAVs.
void TestSceneRegion()
{
    // Unreal at 66.7 %: 2560x1440 of 3840x2160, at the origin.
    SceneRegion region = RegionOf(0.0f, 0.0f, 2560.0f, 1440.0f, 3840, 2160);
    CHECK(region.part && region.width == 2560 && region.height == 1440);
    // Rounded one way on one axis (2561x1441 at 66.7 %), and 50 %.
    CHECK(RegionOf(0.0f, 0.0f, 2561.0f, 1441.0f, 3840, 2160).part);
    CHECK(RegionOf(0.0f, 0.0f, 1920.0f, 1080.0f, 3840, 2160).part);
    // The whole target, a letterboxed view, one at an offset, a split screen, a tiny one, nothing: the whole target.
    region = RegionOf(0.0f, 0.0f, 3840.0f, 2160.0f, 3840, 2160);
    CHECK(!region.part && region.width == 3840 && region.height == 2160);
    CHECK(!RegionOf(0.0f, 276.0f, 3840.0f, 1608.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, 3840.0f, 1608.0f, 3840, 2160).part);
    CHECK(!RegionOf(640.0f, 0.0f, 2560.0f, 1440.0f, 3840, 2160).part);
    region = RegionOf(640,360,2560,1440,3840,2160,true);
    CHECK(region.part && region.x == 640 && region.y == 360 && region.width == 2560 && region.height == 1440);
    CHECK(!RegionOf(1281,1,2560,1440,3840,2160,true).part);
    CHECK(!RegionOf(1,721,2560,1440,3840,2160,true).part);
    CHECK(!RegionOf(-1,0,2560,1440,3840,2160,true).part);
    CHECK(!RegionOf(0.0f, 0.0f, 1920.0f, 2160.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, 32.0f, 18.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, 0.0f, 0.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, std::nanf(""), 1440.0f, 3840, 2160).part);
    // An upsampling pass of 8x8 groups covers 3840x2160 (480x270 groups); one over the scene's part does not, nor
    // one of 16x16 groups or one whose groups are not known.
    CHECK(CoversImage(480, 270, 3840, 2160));
    CHECK(!CoversImage(320, 180, 3840, 2160));
    CHECK(!CoversImage(240, 135, 3840, 2160));
    CHECK(!CoversImage(0, 0, 3840, 2160));
    // Unreal: the menu says to set its screen percentage, rather than its resolution.
    ResolutionInputs in;
    in.mode = DlssMode::eQuality;
    in.bridged = true;
    in.dlss = true;
    in.atWindow = true;
    in.windowWidth = 3840;
    in.windowHeight = 2160;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    in.unreal = true;
    ResolutionStep step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "screen_percentage") && step.width == 2560 && step.height == 1440);
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    in.unreal = false;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    CHECK(Same(PlanResolution(in).why, "game_sets_resolution"));
    // The mod sets the screen percentage itself (alpha.30): asking until the scene comes at the mode's size, which
    // counts within two pixels for Unreal (Balanced: 2227x1253 asked, the engine rounds up to 2228x1253).
    in.unreal = true;
    in.unrealControl = true;
    CHECK(Same(PlanResolution(in).why, "asking") && !PlanResolution(in).ask);
    in.mode = DlssMode::eBalanced;
    in.gameWidth = 2228;
    in.gameHeight = 1253;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    in.unreal = false;
    in.unrealControl = false;
    CHECK(!Same(PlanResolution(in).why, "at_mode"));
    // Vectors being proven again (alpha.32): an Unreal game the mod sets keeps the mode's size (waiting, not asked
    // back to DLAA's); any other game goes back to the window's size (here it is there already: waiting).
    in.unreal = true;
    in.unrealControl = true;
    in.ready = false;
    ResolutionStep relearning = PlanResolution(in);
    CHECK(relearning.mode == DlssMode::eBalanced && relearning.width == 2227 && Same(relearning.why, "waiting_for_motion"));
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    relearning = PlanResolution(in);
    CHECK(relearning.mode == DlssMode::eBalanced && Same(relearning.why, "asking"));
    in.unrealControl = false;
    relearning = PlanResolution(in);
    CHECK(relearning.mode == DlssMode::eDlaa && Same(relearning.why, "waiting_for_motion"));
    in.ready = true;
}

void TestConsoleVariables()
{
    // An FConsoleVariable<float> as Unreal Engine 4.21 lays it out: vtable, help FString, flags, a bool, a delegate
    // (pointer, size), then the value twice.
    uint8_t object[96]{};
    const uint64_t vtable = 0x7FF612345678ull, help = 0x1F2E3D4C5B60ull;
    std::memcpy(object, &vtable, 8);
    std::memcpy(object + 8, &help, 8);
    const int32_t helpLength = 120, flags = 0x8001;
    std::memcpy(object + 16, &helpLength, 4);
    std::memcpy(object + 20, &helpLength, 4);
    std::memcpy(object + 24, &flags, 4);
    const float value = 100.0f;
    std::memcpy(object + 48, &value, 4);
    std::memcpy(object + 52, &value, 4);
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == 48);
    std::memcpy(object + 72, &value, 4);
    std::memcpy(object + 76, &value, 4);
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == -1); // ambiguous
    std::memset(object + 72, 0, 8);
    CHECK(ValuePairOffset(object, sizeof(object), SIZE_MAX, 1.0f, 400.0f) == -1);
    CHECK(ValuePairOffset(nullptr, 64, 24, 1.0f, 400.0f) == -1);
    // Zeros (padding, an empty delegate) are no value of 1 or more; a value the render thread has not caught up with
    // yet is no pair.
    const float other = 66.667f;
    std::memcpy(object + 52, &other, 4);
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == -1);
    std::memcpy(object + 56, &other, 4); // equal at +52, not aligned as a pair
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == -1);
    // An FConsoleVariable<int32> of the same layout: its pair at the same place.
    uint8_t ints[96]{};
    const int32_t one = 1, two = 2;
    std::memcpy(ints + 48, &one, 4);
    std::memcpy(ints + 52, &one, 4);
    int32_t read = -1;
    CHECK(IntPairAt(ints, sizeof(ints), 48, 0, 1, read) && read == 1);
    std::memcpy(ints + 52, &two, 4);
    CHECK(!IntPairAt(ints, sizeof(ints), 48, 0, 1, read));
    CHECK(!IntPairAt(ints, sizeof(ints), 92, 0, 1, read));
    CHECK(!IntPairAt(ints, sizeof(ints), SIZE_MAX, 0, 1, read));
    CHECK(!IntPairAt(ints, sizeof(ints), 28, 0, 1, read));
    ConsoleOverride control;
    uint32_t gameValue = 100;
    const auto replace = [&](uint32_t expected, uint32_t desired) {
        if (gameValue != expected) return false;
        gameValue = desired;
        return true;
    };
    CHECK(control.Update(true, gameValue, 100, replace) && !control.owned);  // already the game's
    CHECK(!control.Update(true, 90, 50, replace) && !control.owned && gameValue == 100);
    CHECK(control.Update(true, gameValue, 50, replace) && control.owned && gameValue == 50);
    CHECK(control.Update(true, gameValue, 67, replace) && gameValue == 67);
    CHECK(control.Update(false, gameValue, 0, replace) && !control.owned && gameValue == 100);
    CHECK(control.Update(true, gameValue, 50, replace));
    gameValue = 80;   // another writer won the race after our read
    CHECK(!control.Update(false, 50, 0, replace) && gameValue == 80);
    CHECK(control.Update(false, gameValue, 0, replace) && !control.owned && gameValue == 80);
    CHECK(control.Update(true, gameValue, 67, replace));
    gameValue = 90;   // game changed the setting while the override was active
    CHECK(control.Update(true, gameValue, 67, replace));
    CHECK(control.Update(false, gameValue, 0, replace) && gameValue == 90);
    // FConsoleManager's map entry: the name's buffer, its length with the zero ("r.ScreenPercentage": 19), its
    // capacity, the object.
    ConsoleMapEntry entry;
    entry.name = 0x2A0000001230ull;
    entry.length = 19;
    entry.capacity = 19;
    entry.object = 0x2A0000004560ull;
    CHECK(ConsoleEntryOf(entry, 0x2A0000001230ull, 19));
    CHECK(!ConsoleEntryOf(entry, 0x2A0000001230ull, 24));
    entry.capacity = 12;
    CHECK(!ConsoleEntryOf(entry, 0x2A0000001230ull, 19));
    entry.capacity = 19;
    entry.object = 0x2A0000004561ull;
    CHECK(!ConsoleEntryOf(entry, 0x2A0000001230ull, 19));
}

void TestComputeEffects()
{
    constexpr uint32_t w = 3840, h = 2160;
    EffectRead vectors = Read(35, w, h, DXGI_FORMAT_R16G16_UNORM, true, true);
    vectors.vectors = true;
    vectors.order = 3;
    EffectRead depth = Read(44, w, h, DXGI_FORMAT_R24G8_TYPELESS, true, true);
    depth.order = 1;
    EffectRead gbufferA = Read(24, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS, true, true);
    gbufferA.order = 2;
    EffectRead gbufferB = Read(90, w, h, DXGI_FORMAT_B8G8R8A8_TYPELESS, true, true);
    gbufferB.order = 4;
    EffectRead sceneColour = Read(10, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, true);
    sceneColour.order = 9;
    const EffectRead history = Read(11, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, false, true);
    const EffectWrite outputs[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), Write(13, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)};
    {
        const EffectRead reads[] = {depth, gbufferA, gbufferB, sceneColour, vectors, history};
        const EffectVerdict verdict = JudgeComputeEffect(reads, 6, outputs, 2, w, h);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 3 && verdict.histories == 1 && verdict.pictures == 3);
        // The full-screen rule finds nothing in it: three pictures of this frame.
        CHECK(JudgeEffect(reads, 6, outputs, 2, w, h).effect == GameEffect::eNone);
    }
    // The picture is the one drawn into last, wherever it is among the reads.
    {
        const EffectRead reads[] = {sceneColour, history, vectors, gbufferB, depth};
        const EffectVerdict verdict = JudgeComputeEffect(reads, 5, outputs, 2, w, h);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 0);
    }
    // No history: a pass of this frame only (a light or reflection pass).
    {
        const EffectRead reads[] = {depth, gbufferA, sceneColour, vectors};
        CHECK(JudgeComputeEffect(reads, 4, outputs, 2, w, h).effect == GameEffect::eNone);
    }
    // No vectors.
    {
        const EffectRead reads[] = {depth, sceneColour, history};
        CHECK(JudgeComputeEffect(reads, 3, outputs, 2, w, h).effect == GameEffect::eNone);
    }
    // Writing the picture it reads, only a reduced image, a picture wider or taller than the scene, or something of the
    // scene's size that is no picture: not the anti-aliasing. A reduced copy beside its output is (Unreal's half-size
    // copy for bloom).
    {
        const EffectRead reads[] = {depth, sceneColour, vectors, history};
        const EffectWrite same[] = {Write(10, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, same, 1, w, h).effect == GameEffect::eNone);
        const EffectWrite half[] = {Write(12, w / 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, half, 1, w, h).effect == GameEffect::eNone);
        const EffectWrite withHalf[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), Write(14, w / 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, withHalf, 2, w, h).effect == GameEffect::eTemporalAa);
        const EffectWrite wider[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), Write(14, w * 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, wider, 2, w, h).effect == GameEffect::eNone);
        const EffectWrite mask[] = {Write(12, w, h, DXGI_FORMAT_R8_UNORM)};
        CHECK(JudgeComputeEffect(reads, 4, mask, 1, w, h).effect == GameEffect::eNone);
        CHECK(JudgeComputeEffect(reads, 4, outputs, 0, w, h).effect == GameEffect::eNone);
    }
    // Unreal below 100 % screen percentage (alpha.31): the scene's targets at its render size (1920x1080 at 50 %), the
    // pass reads them and its history at the output's size, and writes the output's size.
    {
        constexpr uint32_t sw = 1920, sh = 1080;
        EffectRead lowVectors = Read(35, sw, sh, DXGI_FORMAT_R16G16_UNORM, true, true);
        lowVectors.vectors = true;
        lowVectors.order = 2;
        EffectRead scene = Read(10, sw, sh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, true);
        scene.order = 5;
        const EffectRead upHistory = Read(11, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, false, true);
        const EffectRead reads[] = {scene, lowVectors, upHistory};
        const EffectWrite output[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        const EffectVerdict verdict = JudgeComputeEffect(reads, 3, output, 1, sw, sh);
        CHECK(JudgePixelEffect(reads, 3, output, 1, sw, sh, true).effect == GameEffect::eTemporalAa);
        CHECK(JudgePixelEffect(reads, 3, output, 1, sw, sh, false).effect == GameEffect::eNone);
        const EffectRead lowHistory[] = {scene, lowVectors, Read(11,sw,sh,scene.format,false,true)};
        CHECK(JudgePixelEffect(lowHistory, 3, output, 1, sw, sh, true).effect == GameEffect::eNone);
        const EffectRead extraPicture[] = {scene, lowVectors, upHistory, scene};
        CHECK(JudgePixelEffect(extraPicture, 4, output, 1, sw, sh, true).effect == GameEffect::eNone);
        const EffectWrite extraTarget[] = {output[0],Write(13,w,h,output[0].format)};
        CHECK(JudgePixelEffect(reads, 3, extraTarget, 2, sw, sh, true).effect == GameEffect::eNone);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 0 && verdict.histories == 1);
        // An output of another shape, or more than four times the scene, is no image of it.
        const EffectWrite wide[] = {Write(12, w, sh, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 3, wide, 1, sw, sh).effect == GameEffect::eNone);
        const EffectWrite huge[] = {Write(12, sw * 5, sh * 5, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 3, huge, 1, sw, sh).effect == GameEffect::eNone);
        CHECK(ShapedLike(3840, 2160, 1920, 1080) && ShapedLike(1920, 1080, 1920, 1080) && ShapedLike(3840, 2160, 2560, 1440));
        CHECK(!ShapedLike(1280, 720, 1920, 1080) && !ShapedLike(3840, 1600, 1920, 1080) && !ShapedLike(3840, 2160, 0, 0));
    }
    // No picture of this frame: a pass that only reads last frame's (a history copy).
    {
        const EffectRead reads[] = {vectors, history};
        CHECK(JudgeComputeEffect(reads, 2, outputs, 2, w, h).effect == GameEffect::eNone);
    }
}

// Frames of a pass's constants: 64 floats each, a frame counter, the time, a colour, the offset in some unit, and
// (where asked) last frame's offset next to it, and a dither value that repeats but is not centred.
std::vector<float> JitterRows(uint32_t frames, uint32_t period, float scaleX, float scaleY, uint32_t at, bool previous, float spread = 0.75f)
{
    std::vector<float> rows(size_t(frames) * 64, 0.0f);
    for (uint32_t frame = 0; frame < frames; ++frame)
    {
        float* row = rows.data() + size_t(frame) * 64;
        const uint32_t sample = (frame + 3) % period;
        const auto offset = [&](uint32_t s, uint32_t axis) {
            return (Halton(s + 1, axis ? 3u : 2u) - 0.5f) * spread / (axis ? scaleY : scaleX);
        };
        row[0] = float(frame);                       // a counter
        row[1] = 0.016f * float(frame);              // time
        row[2] = 0.25f; row[3] = 0.5f; row[4] = 0.75f; row[5] = 1.0f;
        row[at] = offset(sample, 0);
        row[at + 1] = offset(sample, 1);
        if (previous) {
            const uint32_t before = (frame + 2) % period;
            row[at + 2] = offset(before, 0);
            row[at + 3] = offset(before, 1);
        }
        row[40] = Halton(sample + 1, 5u);           // a dither value in [0, 1): repeats, not centred
        row[41] = Halton(sample + 1, 7u);
    }
    return rows;
}

// Subnautica's temporal anti-aliasing constants as the game logged them on 14 Nov (alpha.10): four constant buffers of
// 64 floats a frame, 36 read of the first two (the rest NaN). Its camera offset repeats every 4 frames, between 0 and
// +0.225 pixel across and 0 and +0.4 down (never centred): in texture coordinates at slot 0 floats 24-25, and in clip
// space in its projection at slot 2 floats 32-33; slot 2 floats 52-53 move with it in another matrix, slot 1 floats
// 0-3 grow with time, and slot 1 and slot 3 hold values that wobble every 4th frame but are 1 or more.
// `uvPair` false: slot 0 floats 24-25 held at 0, as an engine keeping the offset only in its projection would.
std::vector<float> SubnauticaRows(uint32_t frames, bool uvPair)
{
    constexpr uint32_t stride = 256;
    static const float uvX[4] = {3.90625e-05f, 1.95313e-05f, 5.85938e-05f, 0.0f};
    static const float uvY[4] = {0.000185185f, 0.000123457f, 6.17284e-05f, 0.0f};
    static const float clipX[4] = {7.81546e-05f, 3.90531e-05f, 0.000117159f, 0.0f};
    static const float clipY[4] = {0.000370367f, 0.000246912f, 0.000123456f, 0.0f};
    static const float otherX[4] = {8.02179e-05f, 4.00841e-05f, 0.000120252f, 0.0f};
    static const float otherY[4] = {0.000213832f, 0.000142554f, 7.12772e-05f, 0.0f};
    static const float slot0[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0.000260417f, 0.000462963f, 3840, 2160, 1, 1, 0, 0,
        0.000260417f, 0.000462963f, 3840, 2160, 0.000260417f, 0.000462963f, 3840, 2160, 0, 0, -6.5f, -6.5f, 0.3f, 0, 0, 0,
        0.9f, 0.68f, 6000, 0};
    static const float slot1[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 1.75f, -0.0f, 0, -1, 0.3f, 1000, 0.001f, 3840, 2160, 1.00026f, 1.00046f, 3332.33f, 1, 3.33233f, 0.00100017f,
        8.88889f, 5, 0, 0};
    static const float slot2[64] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0.974279f, 0, 0, 0, 0, 1.73205f, 0, 0,
        0, 0, -1.0006f, -1, 0, 0, -0.60018f, 0, 1.0264f, 0, -0.0f, 0, 0, 0.57735f, -0.0f, 0,
        0, 0, -0.0f, -1.66617f, 0, 0, -1, 1.66717f, 1, 0, 0, 0, 0, 0.971961f, -0.235142f, 0};
    static const float slot3[64] = {0, 1.23709f, 2.1201f, 6.59838f, 0, 0.352369f, 5.77711f, 48.9945f, 0, -1.41708f, 13.0911f,
        251.583f, 0, -4.95598f, 27.7192f, 1127.94f, 6.59838f, 48.9945f, 251.583f, 1127.94f, -0.000532557f, 1, 0.0481185f, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
        -0.0752677f, -0.0337886f, 0.0204189f, 0, -3.7141e-09f, 0.0806072f, 0.0216115f, 0, 0.0609506f, -0.0417254f, 0.0252152f, 0,
        0.12085f, 0.238769f, 0.0299609f, 1,
        -0.0276219f, -0.0123998f, 0.0147961f, 0, -1.36301e-09f, 0.0295814f, 0.0156603f, 0, 0.0223678f, -0.0153125f, 0.0182716f, 0,
        0.62085f, 0.327881f, 0.106432f, 1};
    std::vector<float> rows(size_t(frames) * stride, std::nanf(""));
    for (uint32_t frame = 0; frame < frames; ++frame)
    {
        float* row = rows.data() + size_t(frame) * stride;
        const uint32_t sample = frame % 4;
        for (uint32_t index = 0; index < 36; ++index)
        {
            row[index] = slot0[index];
            row[64 + index] = slot1[index];
        }
        for (uint32_t index = 0; index < 64; ++index)
        {
            row[128 + index] = slot2[index];
            row[192 + index] = slot3[index];
        }
        if (uvPair) {
            row[24] = uvX[sample];
            row[25] = uvY[sample];
        }
        for (uint32_t index = 0; index < 4; ++index) row[64 + index] = 0.0318929f * float(index + 1) * (1.0f + 0.04f * float(frame));
        row[64 + 22] = sample == 3 ? 999.936f : 1000.0f;
        row[64 + 23] = sample == 3 ? 0.00100006f : 0.001f;
        row[128 + 32] = clipX[sample];
        row[128 + 33] = clipY[sample];
        row[128 + 52] = otherX[sample];
        row[128 + 53] = otherY[sample];
        if (sample == 3)
            for (const uint32_t index : {3u, 5u, 6u, 7u, 9u, 10u, 11u}) row[192 + index] *= 1.00002f;
    }
    return rows;
}

void TestGameJitter()
{
    constexpr uint32_t w = 1920, h = 1080;
    // In texture coordinates, period 8 (Unity's post-processing stack): found, as "uv".
    {
        const std::vector<float> rows = JitterRows(64, 8, float(w), float(h), 12, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 12 && find.period == 8 && Same(find.unit, "uv"));
        CHECK(Close(find.scaleX, float(w)) && Close(find.scaleY, float(h)));
    }
    // In pixels, period 16, with last frame's offset stored after it: this frame's is the one found.
    {
        const std::vector<float> rows = JitterRows(64, 16, 1.0f, 1.0f, 20, true);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 20 && find.period == 16 && Same(find.unit, "pixels") && find.candidates >= 2);
    }
    // Last frame's offset stored first: still this frame's.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 30, true);
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            float* row = rows.data() + size_t(frame) * 64;
            std::swap(row[30], row[32]);
            std::swap(row[31], row[33]);
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 32 && find.period == 8);
    }
    // Last frame's offset at 20 and this frame's at 22 (the float pair 21-22 mixes them): this frame's.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 20, true);
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            float* row = rows.data() + size_t(frame) * 64;
            std::swap(row[20], row[22]);
            std::swap(row[21], row[23]);
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 22);
    }
    // In clip space (twice the texture-coordinate value): "clip", at half the scene's size per unit.
    {
        const std::vector<float> rows = JitterRows(64, 8, float(w) * 0.5f, float(h) * 0.5f, 8, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 8 && Same(find.unit, "clip") && Close(find.scaleX, float(w) * 0.5f));
    }
    // Unreal Engine 4's view buffer: the offset in its projection (clip space, y up) at floats 8-9 and in pixels
    // (TemporalAAParams.zw) at floats 22-23: the pixels are taken, though the projection's come first.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 22, false);
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            float* row = rows.data() + size_t(frame) * 64;
            row[8] = row[22] * 2.0f / float(w);
            row[9] = -row[23] * 2.0f / float(h);
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 22 && find.period == 8 && Same(find.unit, "pixels") && find.candidates >= 2);
    }
    // Subnautica's, never centred (alpha.10 found nothing in the game): the texture-coordinate pair at slot 0 floats 24-25,
    // period 4, 0.15 pixel across in the first frame; without it, the projection's at slot 2 floats 32-33, in clip space.
    {
        constexpr uint32_t sw = 3840, sh = 2160;
        const std::vector<float> rows = SubnauticaRows(64, true);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 256, 64, sw, sh);
        CHECK(find.found && find.index == 24 && find.period == 4 && Same(find.unit, "uv"));
        CHECK(Close(find.scaleX, float(sw)) && Close(find.scaleY, float(sh)));
        CHECK(std::fabs(rows[24] * find.scaleX - 0.15f) < 1e-4f && std::fabs(rows[25] * find.scaleY - 0.4f) < 1e-4f);
        const std::vector<float> projection = SubnauticaRows(64, false);
        const GameJitterFind clip = FindGameJitter(projection.data(), 64, 256, 64, sw, sh);
        CHECK(clip.found && clip.index == 128 + 32 && clip.period == 4 && Same(clip.unit, "clip"));
        CHECK(std::fabs(projection[128 + 32] * clip.scaleX - 0.15f) < 1e-3f && std::fabs(projection[128 + 33] * clip.scaleY - 0.4f) < 1e-3f);
    }
    // A pattern moving one axis at a time (a rotated grid of four): each axis changes every other frame; found.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        static const float grid[4][2] = {{-0.25f, -0.25f}, {0.25f, -0.25f}, {0.25f, 0.25f}, {-0.25f, 0.25f}};
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            rows[size_t(frame) * 64 + 12] = grid[frame % 4][0];
            rows[size_t(frame) * 64 + 13] = grid[frame % 4][1];
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 12 && find.period == 4 && Same(find.unit, "pixels"));
    }
    // A pair never spans two constant buffers: at the last float of a 32-float block it is not found there.
    {
        const std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 31, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 32, w, h);
        CHECK(!find.found || find.index != 31);
    }
    // No offset at all (a game without one): nothing, though the dither repeats.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        for (uint32_t frame = 0; frame < 64; ++frame) rows[size_t(frame) * 64 + 12] = rows[size_t(frame) * 64 + 13] = 0.0f;
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(!find.found);
        // The log's account: the dither (repeating every 8 frames, reaching 0.8 and 0.86) was the first to repeat.
        CHECK(find.outOfPixel >= 1 && find.nearIndex == 40 && find.nearPeriod == 8 && find.steady >= 1 && find.notNumbers >= 1);
        CHECK(Close(find.nearX, 0.8f) && find.nearY > 0.85f && find.nearY < 0.86f);
    }
    // An offset that never repeats (random each frame): nothing, DLSS could not know this frame's in time.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        uint32_t seed = 12345;
        for (uint32_t frame = 0; frame < 64; ++frame)
            for (uint32_t axis = 0; axis < 2; ++axis)
            {
                seed = seed * 1664525u + 1013904223u;
                rows[size_t(frame) * 64 + 12 + axis] = float(seed >> 8) / 16777216.0f - 0.5f;
            }
        CHECK(!FindGameJitter(rows.data(), 64, 64, 64, w, h).found);
    }
    // Not read for one frame (NaN): not found from those frames.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        rows[size_t(10) * 64 + 12] = std::nanf("");
        CHECK(!FindGameJitter(rows.data(), 64, 64, 64, w, h).found);
    }
    // Unreal's temporal upsampling (alpha.31): 18 frames at 67 %, 72 at 33 % (found over 160 frames, not over 64).
    {
        const std::vector<float> rows = JitterRows(64, 18, 1.0f, 1.0f, 12, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 12 && find.period == 18 && Same(find.unit, "pixels"));
        const std::vector<float> longer = JitterRows(160, 72, 1.0f, 1.0f, 12, false);
        CHECK(!FindGameJitter(longer.data(), 64, 64, 64, w, h).found);
        const GameJitterFind slow = FindGameJitter(longer.data(), 160, 64, 64, w, h);
        CHECK(slow.found && slow.index == 12 && slow.period == 72);
    }
    // Too few frames for a period of 32 to show twice, or for anything: nothing.
    {
        const std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        CHECK(!FindGameJitter(rows.data(), 8, 64, 64, w, h).found);
    }
    const Settings defaults;
    CHECK(!defaults.gameJitterFlipX && !defaults.gameJitterFlipY);
}

// ---------------------------------------------------------------- the generator's camera (camfov.1)
// A pinhole camera's step as the composer's fit holds it: X_before = R X_now + t, K = diag(fx, fy, 1), near n;
// reversed depth d = n / Z, standard d = 1 - n / Z. In float, as FeedFrame::camera carries it.
struct LensCase
{
    double fovDegrees, yaw, pitch, roll;   // degrees
    double t[3];
};

void LensRotation(double yaw, double pitch, double roll, double R[3][3])
{
    const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch), cr = std::cos(roll),
                 sr = std::sin(roll);
    const double ry[3][3] = {{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}};
    const double rx[3][3] = {{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}};
    const double rz[3][3] = {{cr, -sr, 0}, {sr, cr, 0}, {0, 0, 1}};
    double a[3][3]{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) a[i][j] += ry[i][k] * rx[k][j];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            R[i][j] = 0;
            for (int k = 0; k < 3; ++k) R[i][j] += a[i][k] * rz[k][j];
        }
}

void LensFit(double fx, double fy, const double R[3][3], const double t[3], double nearPlane, bool reversed, float c[11])
{
    const double k[3] = {fx, fy, 1.0};
    double m[3][4]{};   // columns x, y, d, 1
    for (int i = 0; i < 3; ++i) {
        const double a0 = k[i] * R[i][0] / fx, a1 = k[i] * R[i][1] / fy, a2 = k[i] * R[i][2], b = k[i] * t[i] / nearPlane;
        m[i][0] = a0;
        m[i][1] = a1;
        m[i][2] = reversed ? b : -b;
        m[i][3] = reversed ? a2 : a2 + b;
    }
    const double w = m[2][3];
    const int order[11][2] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {1, 0}, {1, 1}, {1, 2}, {1, 3}, {2, 0}, {2, 1}, {2, 2}};
    for (int index = 0; index < 11; ++index) c[index] = float(m[order[index][0]][order[index][1]] / w);
}

// floor.2: the camera offset looked for again where it was, at the size the game has now.
void TestRefindGameJitter()
{
    constexpr uint32_t w = 1920, h = 1080, lowW = 1280, lowH = 720;
    // Found at 1920x1080 in uv, every 8 frames, at floats 12-13.
    const std::vector<float> found = JitterRows(64, 8, float(w), float(h), 12, false);
    const GameJitterFind known = FindGameJitter(found.data(), 64, 64, 64, w, h);
    CHECK(known.found && known.index == 12 && known.period == 8 && Same(known.unit, "uv"));
    // The game at 1280x720: the same place, other values; 24 frames of them are enough, with the new scale.
    const std::vector<float> after = JitterRows(24, 8, float(lowW), float(lowH), 12, false);
    GameJitterFind again = RefindGameJitter(after.data(), 24, 64, known, lowW, lowH);
    CHECK(again.found && again.index == 12 && again.period == 8 && Same(again.unit, "uv"));
    CHECK(Close(again.scaleX, float(lowW)) && Close(again.scaleY, float(lowH)) && again.candidates == 1u);
    // A window across the change: the values do not repeat over it, nothing yet.
    std::vector<float> across(size_t(24) * 64);
    const std::vector<float> before = JitterRows(24, 8, float(w), float(h), 12, false);
    for (uint32_t frame = 0; frame < 24; ++frame)
        std::memcpy(across.data() + size_t(frame) * 64, (frame < 12 ? before : after).data() + size_t(frame) * 64, 64 * sizeof(float));
    CHECK(!RefindGameJitter(across.data(), 24, 64, known, lowW, lowH).found);
    // Too few frames: fewer than 16, or fewer than two periods.
    CHECK(!RefindGameJitter(after.data(), 15, 64, known, lowW, lowH).found);
    GameJitterFind longPeriod = known;
    longPeriod.period = 16;
    const std::vector<float> sixteen = JitterRows(24, 16, float(lowW), float(lowH), 12, false);
    CHECK(!RefindGameJitter(sixteen.data(), 24, 64, longPeriod, lowW, lowH).found);
    // Somewhere else, or nothing remembered: nothing.
    GameJitterFind elsewhere = known;
    elsewhere.index = 30;
    CHECK(!RefindGameJitter(after.data(), 24, 64, elsewhere, lowW, lowH).found);
    CHECK(!RefindGameJitter(after.data(), 24, 64, GameJitterFind{}, lowW, lowH).found);
    CHECK(!RefindGameJitter(nullptr, 24, 64, known, lowW, lowH).found);
    // Values that stand still (the game's anti-aliasing switched off): nothing.
    std::vector<float> steady = after;
    for (uint32_t frame = 0; frame < 24; ++frame)
    {
        steady[size_t(frame) * 64 + 12] = 0.0001f;
        steady[size_t(frame) * 64 + 13] = 0.0002f;
    }
    CHECK(!RefindGameJitter(steady.data(), 24, 64, known, lowW, lowH).found);
    // The same values read as uv at a far larger size reach past half a pixel: nothing.
    CHECK(!RefindGameJitter(after.data(), 24, 64, known, 4 * lowW, 4 * lowH).found);
    // In pixels the scale stays 1 whatever the size.
    const std::vector<float> pixels = JitterRows(64, 8, 1.0f, 1.0f, 20, false);
    const GameJitterFind inPixels = FindGameJitter(pixels.data(), 64, 64, 64, w, h);
    CHECK(inPixels.found && Same(inPixels.unit, "pixels"));
    again = RefindGameJitter(pixels.data(), 24, 64, inPixels, lowW, lowH);
    CHECK(again.found && again.index == 20 && Close(again.scaleX, 1.0f) && Close(again.scaleY, 1.0f));
}

void TestGeneratorLens()
{
    constexpr double kDegree = 3.14159265358979323846 / 180.0;
    const double aspect = 16.0 / 9.0, nearPlane = 0.1;
    const LensCase cases[] = {
        {40.0, 2.5, 0.0, 0.0, {0.0, 0.0, 0.0}},
        {47.0, 2.0, 1.0, 0.2, {0.05, 0.01, -0.03}},
        {60.0, -3.0, -0.6, 0.0, {-0.2, 0.0, 0.1}},
        {75.0, 0.0, 1.5, 0.0, {0.0, 0.02, 0.3}},
    };
    for (const bool reversed : {true, false})
        for (const LensCase& lens : cases) {
            const double fy = 1.0 / std::tan(0.5 * lens.fovDegrees * kDegree), fx = fy / aspect;
            double R[3][3]{};
            LensRotation(lens.yaw * kDegree, lens.pitch * kDegree, lens.roll * kDegree, R);
            float c[11]{};
            LensFit(fx, fy, R, lens.t, nearPlane, reversed, c);
            // The field of view a turn tells, whichever way the depth runs and however the camera also moved.
            const LensSample sample = SampleLens(c, reversed, aspect);
            CHECK(sample.valid && std::fabs(sample.fovY / kDegree - lens.fovDegrees) < 0.05);
            // The step comes back as it was taken.
            double turn[3][3]{}, move[3]{};
            CHECK(CameraStep(c, reversed, fx, fy, nearPlane, turn, move));
            double worst = 0.0;
            for (int i = 0; i < 3; ++i) {
                worst = (std::max)(worst, std::fabs(move[i] - lens.t[i]));
                for (int j = 0; j < 3; ++j) worst = (std::max)(worst, std::fabs(turn[i][j] - R[i][j]));
            }
            CHECK(worst < 1e-4);
        }
    // A camera that stands still, or barely turns, tells nothing of its lens; nor does no fit at all.
    {
        double still[3][3]{};
        LensRotation(0.0, 0.0, 0.0, still);
        const double t[3] = {0.0, 0.0, 0.1};
        float c[11]{};
        LensFit(1.0, 1.7, still, t, nearPlane, true, c);
        CHECK(!SampleLens(c, true, aspect).valid);
        LensRotation(0.1 * kDegree, 0.0, 0.0, still);
        LensFit(1.0, 1.7, still, t, nearPlane, true, c);
        CHECK(!SampleLens(c, true, aspect).valid);
        CHECK(!SampleLens(nullptr, true, aspect).valid);
    }
    // A fit that is no turn (a sign the wrong way) gives no field of view.
    {
        const float c[11] = {1, 0, 0, 0.05f, 0, 1, 0, 0, 0.05f, 0, 0};
        CHECK(!SampleLens(c, true, aspect).valid);
    }
    // The estimate: known after kLensMinSamples turns, the median of the last kLensSamples, outliers and all.
    {
        LensEstimate estimate;
        CHECK(!estimate.Known() && estimate.FovY() == 0.0);
        LensSample sample;
        sample.valid = true;
        for (uint32_t index = 0; index + 1 < kLensMinSamples; ++index) {
            sample.fovY = (index % 3 == 0 ? 90.0 : 48.0) * kDegree;
            estimate.Add(sample);
        }
        CHECK(!estimate.Known());
        sample.fovY = 48.0 * kDegree;
        estimate.Add(sample);
        CHECK(estimate.Known() && std::fabs(estimate.FovY() / kDegree - 48.0) < 1e-9);
        estimate.Add(LensSample{});   // not valid: not counted
        CHECK(estimate.Total() == kLensMinSamples);
        for (uint32_t index = 0; index < kLensSamples; ++index) {
            sample.fovY = 52.0 * kDegree;
            estimate.Add(sample);
        }
        CHECK(std::fabs(estimate.FovY() / kDegree - 52.0) < 1e-9);
    }
    // The switch: auto, the stand-in, or degrees in range.
    CHECK(ParseGeneratorFov(nullptr) < 0.0f && ParseGeneratorFov(L"") < 0.0f && ParseGeneratorFov(L"AUTO") < 0.0f);
    CHECK(ParseGeneratorFov(L"standin") == 0.0f && ParseGeneratorFov(L"stand-in") == 0.0f && ParseGeneratorFov(L"off") == 0.0f);
    CHECK(std::fabs(ParseGeneratorFov(L"47.5") - float(47.5 * kDegree)) < 1e-6f);
    CHECK(ParseGeneratorFov(L"10") < 0.0f && ParseGeneratorFov(L"130") < 0.0f && ParseGeneratorFov(L"47x") < 0.0f);
    const Settings defaults;
    CHECK(defaults.generatorFov < 0.0f && defaults.generatorPose);
    // The pose: steps add up to the camera's whole motion, and a run of them stays a rotation.
    {
        Pose pose;
        double truthR[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, truthP[3] = {0, 0, 0};
        for (int step = 0; step < 200; ++step) {
            double R[3][3]{};
            LensRotation((step % 7 - 3) * 0.5 * kDegree, (step % 5 - 2) * 0.3 * kDegree, (step % 3 - 1) * 0.1 * kDegree, R);
            const double t[3] = {0.01 * (step % 4 - 1.5), 0.002 * (step % 3), -0.005};
            double nextR[3][3]{}, nextP[3]{};
            for (int i = 0; i < 3; ++i) {
                nextP[i] = truthP[i];
                for (int j = 0; j < 3; ++j) {
                    nextP[i] += truthR[i][j] * t[j];
                    for (int k = 0; k < 3; ++k) nextR[i][j] += truthR[i][k] * R[k][j];
                }
            }
            std::memcpy(truthR, nextR, sizeof(truthR));
            std::memcpy(truthP, nextP, sizeof(truthP));
            pose.Step(R, t);
        }
        double worst = 0.0;
        for (int i = 0; i < 3; ++i) {
            worst = (std::max)(worst, std::fabs(pose.p[i] - truthP[i]));
            for (int j = 0; j < 3; ++j) worst = (std::max)(worst, std::fabs(pose.r[i][j] - truthR[i][j]));
        }
        CHECK(worst < 1e-9);
        // A step that is not a number leaves the pose where it was.
        const double bad[3] = {std::nan(""), 0.0, 0.0};
        double same[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        const double before = pose.p[0];
        pose.Step(same, bad);
        CHECK(pose.p[0] == before);
    }
}

// d3d12taa.1: what a DirectX 12 anti-aliasing pass's outputs take, and how much of a constant buffer can be read.
void TestTaaOutputs()
{
    const DXGI_FORMAT half4 = DXGI_FORMAT_R16G16B16A16_FLOAT, packed = DXGI_FORMAT_R11G11B10_FLOAT;
    CHECK(CopiesTo(half4, DXGI_FORMAT_R16G16B16A16_TYPELESS) && CopiesTo(DXGI_FORMAT_R16G16B16A16_TYPELESS, half4));
    CHECK(CopiesTo(packed, packed) && !CopiesTo(packed, half4) && !CopiesTo(half4, packed));
    CHECK(!CopiesTo(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM));
    CHECK(CopiesTo(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM));
    CHECK(CopyGroup(DXGI_FORMAT_R16G16_FLOAT) == DXGI_FORMAT_UNKNOWN);

    const EffectRead picture = Read(1, 1920, 1080, half4, true);
    // The pass's image and its history, both of the picture's size: both take it, and DLSS's goes into the first.
    {
        const EffectWrite outputs[] = {Write(2, 1920, 1080, DXGI_FORMAT_R16G16B16A16_TYPELESS), Write(3, 1920, 1080, half4)};
        const bool whole[] = {true, true};
        const TaaOutputs placed = PlaceTaaOutputs(picture, outputs, whole, 2, 240, 135);
        CHECK(placed.takes == 3u && placed.dlss == 0 && placed.others == 0);
    }
    // A reduced copy for the game's bloom takes nothing: the pass has to run for it.
    {
        const EffectWrite outputs[] = {Write(4, 960, 540, half4), Write(2, 1920, 1080, half4)};
        const bool whole[] = {true, true};
        const TaaOutputs placed = PlaceTaaOutputs(picture, outputs, whole, 2, 240, 135);
        CHECK(placed.takes == 2u && placed.dlss == 1 && placed.others == 1);
    }
    // An output of another family, or a mip of a texture, takes nothing.
    {
        const EffectWrite outputs[] = {Write(2, 1920, 1080, packed)};
        const bool whole[] = {true};
        const TaaOutputs placed = PlaceTaaOutputs(picture, outputs, whole, 1, 240, 135);
        CHECK(placed.takes == 0 && placed.dlss < 0 && placed.others == 1);
        const bool part[] = {false};
        const EffectWrite same[] = {Write(2, 1920, 1080, half4)};
        const TaaOutputs mip = PlaceTaaOutputs(picture, same, part, 1, 240, 135);
        CHECK(mip.takes == 0 && mip.dlss < 0 && mip.others == 1);
    }
    // A pass that upsamples (its output larger, of the scene's shape) gives DLSS its output when its thread groups
    // cover it, and a draw always covers its target.
    {
        const EffectWrite outputs[] = {Write(2, 3840, 2160, half4)};
        const bool whole[] = {true};
        const TaaOutputs covered = PlaceTaaOutputs(picture, outputs, whole, 1, 480, 270);
        CHECK(covered.takes == 0 && covered.dlss == 0 && covered.others == 0);
        CHECK(PlaceTaaOutputs(picture, outputs, whole, 1, 240, 135).dlss < 0);
        CHECK(PlaceTaaOutputs(picture, outputs, whole, 1, 0, 0).dlss == 0);
    }
    // A constant buffer: its view's size, else to the end of the 4 KB page it starts in; whole registers, at most `most`.
    CHECK(ConstantWindow(0, 0, 4096) == 0);
    CHECK(ConstantWindow(0x10000, 0, 4096) == 4096);
    CHECK(ConstantWindow(0x10F00, 0, 4096) == 256);
    CHECK(ConstantWindow(0x10F00, 1024, 4096) == 1024);
    CHECK(ConstantWindow(0x10000, 0, 1000) == 992);
    CHECK(ConstantWindow(0x10100, 72, 4096) == 64);
}

// Unreal Engine 4.21's view buffer as STAR WARS Jedi: Fallen Order writes it (ue4view.1): the translated world-to-clip
// matrix at rows 0-3 (its first frame's values from the game's log, 25 Nov) and the world-to-clip at 4-7, the
// projection with this frame's camera offset at rows 24-27 and without it at 28-31, its inverse at 32-35, last frame's
// projection at 75-78, ClipToPrevClip at 114-117, TemporalAAJitter at 118 and the view's size at 122. `pixelsX`/`pixelsY`:
// the offset as Unreal stores it (TemporalJitterPixels: +x right, +y down) at 2560 x 1440.
std::vector<float> UnrealViewRows(float pixelsX, float pixelsY, float shift = 0.0f, bool jitterRow = true)
{
    constexpr float w = 2560.0f, h = 1440.0f;
    std::vector<float> values(1024, 0.0f);
    const float worldToClip[16] = {0.000194837f, 0.161737f, 0.0f, 0.997564f, 1.29986f, 0.0f, 0.0f, 0.0f, -1.36243e-05f, 2.3052f,
        0.0f, -0.0697565f, 0.0f, 0.0f, 10.0f, 0.0f};
    std::memcpy(values.data(), worldToClip, sizeof(worldToClip));
    std::memcpy(values.data() + 16, worldToClip, sizeof(worldToClip));
    values[16 + 12] = 0.0697732f;
    values[16 + 13] = -415.62f;
    const float clipX = pixelsX * 2.0f / w, clipY = -pixelsY * 2.0f / h;
    const auto projection = [&](uint32_t row, float x, float y) {
        float* const m = values.data() + size_t(row) * 4;
        m[0] = 1.3f;
        m[5] = 2.3111f;
        m[8] = x;
        m[9] = y;
        m[11] = 1.0f;
        m[14] = 10.0f;
    };
    projection(24, shift + clipX, clipY);
    projection(28, shift, 0.0f);
    // Its inverse: no projection (its third row's last entry is 1 / near).
    float* const inverse = values.data() + 32 * 4;
    inverse[0] = 1.0f / 1.3f;
    inverse[5] = 1.0f / 2.3111f;
    inverse[11] = 0.1f;
    inverse[12] = -(shift + clipX) / 1.3f;
    inverse[13] = -clipY / 2.3111f;
    inverse[14] = 1.0f;
    // Last frame's projection, with last frame's offset: a projection too, further on.
    projection(75, shift + 0.1f / w, -0.3f / h);
    const float clipToPrevClip[16] = {0.999f, 0.002f, 0.0f, 0.001f, -0.003f, 1.001f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0005f, 0.01f,
        -0.02f, 0.0f, 1.0f};
    std::memcpy(values.data() + 114 * 4, clipToPrevClip, sizeof(clipToPrevClip));
    if (jitterRow)
    {
        values[118 * 4 + 0] = clipX;
        values[118 * 4 + 1] = clipY;
        values[118 * 4 + 2] = 0.1f / w;
        values[118 * 4 + 3] = -0.3f / h;
    }
    values[122 * 4 + 0] = w;
    values[122 * 4 + 1] = h;
    values[122 * 4 + 2] = 1.0f / w;
    values[122 * 4 + 3] = 1.0f / h;
    return values;
}

void TestUnrealView()
{
    constexpr uint32_t w = 2560, h = 1440;
    // Found by what the rows hold: the offset in pixels as stored, the rows, and ClipToPrevClip in FeedFrame::camera's
    // form, which moves a point as the matrix does (a row vector times it).
    std::vector<float> rows = UnrealViewRows(0.25f, -0.388889f);
    const UnrealView view = ReadUnrealView(rows.data(), 1024, w, h);
    CHECK(view.found && view.projection == 24 && view.withoutOffset && view.jitterRow == 118 && view.cameraRow == 114 && view.cameraKnown);
    CHECK(Close(view.pixelsX, 0.25, 1e-5) && Close(view.pixelsY, -0.388889, 1e-5));
    {
        const float* const m = rows.data() + 114 * 4;
        const float points[3][3] = {{0.0f, 0.0f, 0.05f}, {-0.7f, 0.4f, 0.0f}, {0.9f, -0.8f, 0.6f}};
        for (const auto& p : points)
        {
            const float px = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12];
            const float py = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
            const float pw = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
            const float* const c = view.camera;
            const float cw = c[8] * p[0] + c[9] * p[1] + c[10] * p[2] + 1.0f;
            CHECK(Close((c[0] * p[0] + c[1] * p[1] + c[2] * p[2] + c[3]) / cw, px / pw, 1e-5));
            CHECK(Close((c[4] * p[0] + c[5] * p[1] + c[6] * p[2] + c[7]) / cw, py / pw, 1e-5));
        }
    }
    // The next frame at the rows found: its own offset.
    {
        const std::vector<float> next = UnrealViewRows(-0.125f, 0.0555556f);
        const UnrealView again = ReadUnrealView(next.data(), 1024, w, h, view);
        CHECK(again.found && again.projection == 24 && again.jitterRow == 118 && again.cameraKnown);
        CHECK(Close(again.pixelsX, -0.125, 1e-5) && Close(again.pixelsY, 0.0555556, 1e-5));
    }
    // An off-centre projection carries a shift of its own: the offset is the difference from the copy without it.
    {
        const std::vector<float> shifted = UnrealViewRows(0.375f, 0.166667f, 0.05f);
        const UnrealView found = ReadUnrealView(shifted.data(), 1024, w, h);
        CHECK(found.found && found.withoutOffset && found.jitterRow == 118 && found.cameraKnown);
        CHECK(Close(found.pixelsX, 0.375, 1e-3) && Close(found.pixelsY, 0.166667, 1e-5));
    }
    // An engine that keeps no TemporalAAJitter: the offset alone, no camera.
    {
        const std::vector<float> bare = UnrealViewRows(0.25f, -0.388889f, 0.0f, false);
        const UnrealView found = ReadUnrealView(bare.data(), 1024, w, h);
        CHECK(found.found && found.jitterRow < 0 && found.cameraRow < 0 && !found.cameraKnown && Close(found.pixelsX, 0.25, 1e-5));
    }
    // No offset this frame (a view without temporal anti-aliasing: a shadow's, a capture's): nothing.
    {
        const std::vector<float> still = UnrealViewRows(0.0f, 0.0f);
        CHECK(!ReadUnrealView(still.data(), 1024, w, h).found);
        CHECK(!ReadUnrealView(still.data(), 1024, w, h, view).found);
    }
    // An offset beyond half a pixel is no camera offset: the projection is no ViewToClip.
    {
        const std::vector<float> wide = UnrealViewRows(3.0f, 0.25f);
        CHECK(!ReadUnrealView(wide.data(), 1024, w, h).found);
    }
    // The rows moved (another layout): not at the rows found before, found afresh.
    {
        std::vector<float> moved(1024, 0.0f);
        std::copy(rows.begin(), rows.end() - 32, moved.begin() + 32);
        CHECK(!ReadUnrealView(moved.data(), 1024, w, h, view).found);
        const UnrealView afresh = ReadUnrealView(moved.data(), 1024, w, h);
        CHECK(afresh.found && afresh.projection == 32 && afresh.jitterRow == 126 && afresh.cameraRow == 122 && afresh.cameraKnown);
    }
    // Too short a buffer, or none: nothing.
    CHECK(!ReadUnrealView(rows.data(), 100, w, h).found);
    CHECK(!ReadUnrealView(nullptr, 1024, w, h).found);
    CHECK(!ReadUnrealView(rows.data(), 1024, 0, h).found);
    // UnrealCamera refuses what no camera gives.
    {
        float out[11]{};
        float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
        // Read through a volatile so MSVC cannot fold the 0 into the inlined division and warn (C4723 as an error).
        const volatile float zeroTerm = 0.0f;
        m[15] = zeroTerm;
        CHECK(!UnrealCamera(m, out));   // w's own term 0
        m[15] = 1.0f;
        CHECK(UnrealCamera(m, out) && out[0] == 1.0f && out[5] == 1.0f && out[3] == 0.0f);
        m[2] = std::numeric_limits<float>::quiet_NaN();
        CHECK(!UnrealCamera(m, out));
    }
}

// unityview.1: a camera of the test's (a place, a turn and the jitter its anti-aliasing puts in the projection).
struct UnityTestCamera
{
    double x, y, z, yaw, pitch, jitterX, jitterY;
};

// Unity's worldToCameraMatrix for it, row after row: the camera's right, up and back (minus forward) as rows, and the
// place moved to the origin.
void UnityTestView(const UnityTestCamera& camera, double* v)
{
    const double cosYaw = std::cos(camera.yaw), sinYaw = std::sin(camera.yaw);
    const double cosPitch = std::cos(camera.pitch), sinPitch = std::sin(camera.pitch);
    const double forward[3] = {sinYaw * cosPitch, sinPitch, cosYaw * cosPitch};
    const double right[3] = {cosYaw, 0.0, -sinYaw};
    const double up[3] = {forward[1] * right[2] - forward[2] * right[1], forward[2] * right[0] - forward[0] * right[2],
        forward[0] * right[1] - forward[1] * right[0]};
    const double back[3] = {-forward[0], -forward[1], -forward[2]};
    const double* const axes[3] = {right, up, back};
    const double place[3] = {camera.x, camera.y, camera.z};
    for (int row = 0; row < 3; ++row)
    {
        double moved = 0.0;
        for (int k = 0; k < 3; ++k)
        {
            v[row * 4 + k] = axes[row][k];
            moved += axes[row][k] * place[k];
        }
        v[row * 4 + 3] = -moved;
    }
    v[12] = 0.0;
    v[13] = 0.0;
    v[14] = 0.0;
    v[15] = 1.0;
}

// The projection as Unity's GPU runs it on Direct3D 11 into a render texture: reversed depth (near 1, far 0), rows
// turned over, and the camera's jitter where its anti-aliasing puts it (NDC x gains -p02, y gains -p12 the rows' way).
void UnityTestProjection(const UnityTestCamera& camera, uint32_t width, uint32_t height, bool jittered, double* p)
{
    const double focal = 1.0 / std::tan(45.0 * 3.14159265358979323846 / 180.0), aspect = double(width) / double(height);
    const double nearPlane = 0.03, farPlane = 1700.0;
    const double a = (nearPlane + farPlane) / (nearPlane - farPlane), b = 2.0 * nearPlane * farPlane / (nearPlane - farPlane);
    const double values[16] = {focal / aspect, 0.0, jittered ? -2.0 * camera.jitterX / double(width) : 0.0, 0.0,
        0.0, -focal, jittered ? 2.0 * camera.jitterY / double(height) : 0.0, 0.0,
        0.0, 0.0, -0.5 - 0.5 * a, -0.5 * b,
        0.0, 0.0, -1.0, 0.0};
    std::memcpy(p, values, sizeof(values));
}

void UnityTestMultiply(const double* a, const double* b, double* out)
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += a[row * 4 + k] * b[k * 4 + column];
            out[row * 4 + column] = sum;
        }
}

// UnityPerFrame as the GPU gets it: five colours, glstate_matrix_projection, unity_MatrixV, unity_MatrixInvV,
// unity_MatrixVP (each a column after a column, HLSL's packing, or a row after a row), unity_StereoEyeIndex and
// unity_ShadowColor: 92 floats, the product at float 68 (`lead` floats more before it). `stale`: the first three as
// Unity leaves them when no shader of the pass uses them (nothing, and another camera's view).
std::vector<float> UnityPerFrame(const UnityTestCamera& camera, uint32_t width, uint32_t height, bool columns = true,
    uint32_t lead = 0, double shiftPixels = 0.0, bool stale = false)
{
    double p[16], v[16], inverse[16], vp[16];
    UnityTestProjection(camera, width, height, true, p);
    p[2] -= 2.0 * shiftPixels / double(width);
    UnityTestView(camera, v);
    CHECK(Invert4(v, inverse));
    UnityTestMultiply(p, v, vp);
    if (stale)
    {
        const UnityTestCamera other{-40.0, 12.0, 80.0, 1.2, 0.1, 0.0, 0.0};
        UnityTestView(other, v);
        for (int k = 0; k < 16; ++k) p[k] = inverse[k] = 0.0;
    }
    std::vector<float> values(size_t(lead) + 92, 0.0f);
    for (uint32_t index = 0; index < 20; ++index) values[lead + index] = 0.1f + 0.05f * float(index % 4);
    const double* const matrices[4] = {p, v, inverse, vp};
    for (int which = 0; which < 4; ++which)
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column)
                values[lead + 20 + which * 16 + (columns ? column * 4 + row : row * 4 + column)] = float(matrices[which][row * 4 + column]);
    values[lead + 84] = 0.0f;
    values[lead + 88] = 0.4f;
    values[lead + 89] = 0.4f;
    values[lead + 90] = 0.45f;
    values[lead + 91] = 1.0f;
    return values;
}

// Where `clip` (a homogeneous clip-space point) lands in NDC, and its depth.
void UnityTestNdc(const double* m, const double* world, double& x, double& y, double& d)
{
    double clip[4]{};
    for (int row = 0; row < 4; ++row)
        clip[row] = m[row * 4] * world[0] + m[row * 4 + 1] * world[1] + m[row * 4 + 2] * world[2] + m[row * 4 + 3];
    x = clip[0] / clip[3];
    y = clip[1] / clip[3];
    d = clip[2] / clip[3];
}

void TestSceneCamera()
{
    constexpr uint32_t w = 1280, h = 720;
    const UnityTestCamera before{10.0, -50.0, 300.0, 0.30, -0.20, 0.30, -0.20};
    const UnityTestCamera now{10.2, -50.05, 300.3, 0.32, -0.21, -0.25, 0.40};
    // unity_MatrixVP found by its shape at float 68 (after the projection, view and inverse view, which are no
    // product's), by columns, with the jitter taken out as pixels of the scene.
    const std::vector<float> first = UnityPerFrame(before, w, h);
    const SceneCamera a = FindSceneCamera(first.data(), uint32_t(first.size()), w, h);
    CHECK(a.found && a.offset == 68 && a.columns);
    CHECK(Close(a.jitterX, 0.30, 1e-3) && Close(a.jitterY, -0.20, 1e-3));
    CHECK(Close(CameraFovDegrees(a), 90.0, 1e-3));
    {
        SceneCamera all[4];
        CHECK(FindSceneCameras(first.data(), uint32_t(first.size()), w, h, all, 4) == 1);
    }
    // As Unity leaves the buffer: the projection, view and inverse view hold what other shaders put there last (here
    // nothing, and another camera's view). The product alone is the camera.
    const std::vector<float> stale = UnityPerFrame(before, w, h, true, 0, 0.0, true);
    const SceneCamera s = FindSceneCamera(stale.data(), uint32_t(stale.size()), w, h);
    CHECK(s.found && s.offset == 68 && SameSceneCamera(s, a));
    // The next frame.
    const std::vector<float> second = UnityPerFrame(now, w, h);
    const SceneCamera b = FindSceneCamera(second.data(), uint32_t(second.size()), w, h);
    CHECK(b.found && b.offset == 68 && Close(b.jitterX, -0.25, 1e-3) && Close(b.jitterY, 0.40, 1e-3));
    CHECK(SameSceneCamera(a, a) && !SameSceneCamera(a, b));
    // ClipToPrevClip moves points of this frame's picture to where the frame before's camera saw them, both cameras
    // without their jitter.
    {
        float c[11]{};
        CHECK(CameraClipToPrevClip(a, b, c));
        double pa[16], pb[16], va[16], vb[16], vpa[16], vpb[16];
        UnityTestProjection(before, w, h, false, pa);
        UnityTestProjection(now, w, h, false, pb);
        UnityTestView(before, va);
        UnityTestView(now, vb);
        UnityTestMultiply(pa, va, vpa);
        UnityTestMultiply(pb, vb, vpb);
        // Points 0.5 m to 400 m in front of the camera, across the picture.
        const double offsets[5][3] = {{0.0, 0.0, 0.5}, {1.5, -0.8, 4.0}, {-6.0, 3.0, 25.0}, {40.0, -20.0, 120.0}, {-90.0, 70.0, 400.0}};
        for (const auto& offset : offsets)
        {
            const double cosYaw = std::cos(now.yaw), sinYaw = std::sin(now.yaw);
            const double cosPitch = std::cos(now.pitch), sinPitch = std::sin(now.pitch);
            const double forward[3] = {sinYaw * cosPitch, sinPitch, cosYaw * cosPitch};
            const double right[3] = {cosYaw, 0.0, -sinYaw};
            // `offset`: to the camera's right, up in the world, and ahead.
            const double world[3] = {now.x + forward[0] * offset[2] + right[0] * offset[0], now.y + forward[1] * offset[2] + offset[1],
                now.z + forward[2] * offset[2] + right[2] * offset[0]};
            double x = 0.0, y = 0.0, d = 0.0, px = 0.0, py = 0.0, pd = 0.0;
            UnityTestNdc(vpb, world, x, y, d);
            UnityTestNdc(vpa, world, px, py, pd);
            const double cw = c[8] * x + c[9] * y + c[10] * d + 1.0;
            CHECK(Close((c[0] * x + c[1] * y + c[2] * d + c[3]) / cw, px, 2e-4));
            CHECK(Close((c[4] * x + c[5] * y + c[6] * d + c[7]) / cw, py, 2e-4));
            // The rows counted the other way (TurnCameraRows): y and y' turn over with them.
            float turned[11]{};
            std::memcpy(turned, c, sizeof(turned));
            TurnCameraRows(turned);
            const double tw = turned[8] * x + turned[9] * -y + turned[10] * d + 1.0;
            CHECK(Close((turned[0] * x + turned[1] * -y + turned[2] * d + turned[3]) / tw, px, 2e-4));
            CHECK(Close((turned[4] * x + turned[5] * -y + turned[6] * d + turned[7]) / tw, -py, 2e-4));
        }
    }
    // A camera that stood still: no motion at all.
    {
        float c[11]{};
        CHECK(CameraClipToPrevClip(a, a, c));
        const float identity[11] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        for (int k = 0; k < 11; ++k) CHECK(Close(c[k], identity[k], 1e-5));
    }
    // Stored a row after a row, or further into the buffer: found there.
    {
        const std::vector<float> rows = UnityPerFrame(before, w, h, false);
        const SceneCamera found = FindSceneCamera(rows.data(), uint32_t(rows.size()), w, h);
        CHECK(found.found && found.offset == 68 && !found.columns && SameSceneCamera(found, a));
        const std::vector<float> later = UnityPerFrame(before, w, h, true, 36);
        const SceneCamera moved = FindSceneCamera(later.data(), uint32_t(later.size()), w, h);
        CHECK(moved.found && moved.offset == 104 && SameSceneCamera(moved, a));
    }
    // An off-centre projection's shift of 3 pixels is no jitter: it stays in the camera.
    {
        const std::vector<float> shifted = UnityPerFrame(before, w, h, true, 0, 3.0);
        const SceneCamera found = FindSceneCamera(shifted.data(), uint32_t(shifted.size()), w, h);
        CHECK(found.found && found.jitterX == 0.0f && Close(found.jitterY, -0.20, 1e-3) && !SameSceneCamera(found, a));
    }
    // A motion-vector pass's buffer with the frame before's camera beside this one's: both found, this one's the same
    // camera as UnityPerFrame's.
    {
        std::vector<float> both(first.begin() + 68, first.begin() + 84);
        both.insert(both.end(), second.begin() + 68, second.begin() + 84);
        SceneCamera found[4];
        CHECK(FindSceneCameras(both.data(), uint32_t(both.size()), w, h, found, 4) == 2);
        CHECK(SameSceneCamera(found[0], a) && SameSceneCamera(found[1], b));
    }
    // gamecam.2: pixels square to the scene's shape. A square 90-degree view (a light's, a cube face's) is no camera of
    // a 16:9 scene, though it is one of a square scene (Elden Ring, 6 Dec: such a matrix at its scene's depth draws was
    // taken for the camera); nor are a view's rows read with its forward after them (a depth that is a constant: no
    // inverse), or two views read across (the first one's last row a constant z).
    CHECK(Close(a.pixelShape, 1.0, 1e-3));
    {
        double v[16], vp[16];
        UnityTestView(before, v);
        const double nearPlane = 0.03, farPlane = 1700.0;
        const double za = (nearPlane + farPlane) / (nearPlane - farPlane), zb = 2.0 * nearPlane * farPlane / (nearPlane - farPlane);
        const double cube[16] = {1.0, 0.0, 0.0, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.0, -0.5 - 0.5 * za, -0.5 * zb, 0.0, 0.0, -1.0, 0.0};
        UnityTestMultiply(cube, v, vp);
        std::vector<float> values(16);
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column) values[size_t(column) * 4 + size_t(row)] = float(vp[row * 4 + column]);
        CHECK(!FindSceneCamera(values.data(), 16, w, h).found);
        const SceneCamera onSquare = FindSceneCamera(values.data(), 16, h, h);
        CHECK(onSquare.found && Close(CameraFovDegrees(onSquare), 90.0, 1e-3) && Close(onSquare.pixelShape, 1.0, 1e-3));
        for (int k = 0; k < 12; ++k) values[size_t(k)] = float(v[k]);
        for (int k = 0; k < 4; ++k) values[12 + size_t(k)] = float(v[8 + k]);
        CHECK(!FindSceneCamera(values.data(), 16, w, h).found);
        CHECK(!FindSceneCamera(values.data(), 16, h, h).found);
        std::vector<float> two(32);
        for (int k = 0; k < 16; ++k) two[size_t(k)] = two[16 + size_t(k)] = float(v[k]);
        CHECK(!FindSceneCamera(two.data(), 32, w, h).found);
    }
    // gamecam.2: a depth reversed to a far plane at infinity (z the near plane's distance alone): found, and its
    // ClipToPrevClip moves points as the two cameras see them.
    {
        const auto infinite = [&](const UnityTestCamera& camera, double* vp) {
            double v[16];
            UnityTestView(camera, v);
            const double focal = 1.0 / std::tan(30.0 * 3.14159265358979323846 / 180.0), aspect = double(w) / double(h);
            const double p[16] = {focal / aspect, 0.0, 0.0, 0.0, 0.0, focal, 0.0, 0.0, 0.0, 0.0, 0.0, 0.1, 0.0, 0.0, -1.0, 0.0};
            UnityTestMultiply(p, v, vp);
        };
        double vpa[16], vpb[16];
        infinite(before, vpa);
        infinite(now, vpb);
        std::vector<float> values(32);
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column)
            {
                values[size_t(column) * 4 + size_t(row)] = float(vpa[row * 4 + column]);
                values[16 + size_t(column) * 4 + size_t(row)] = float(vpb[row * 4 + column]);
            }
        const SceneCamera ia = FindSceneCamera(values.data(), 16, w, h);
        const SceneCamera ib = FindSceneCamera(values.data() + 16, 16, w, h);
        CHECK(ia.found && ib.found && ia.columns && Close(CameraFovDegrees(ia), 60.0, 1e-3) && Close(ia.pixelShape, 1.0, 1e-3));
        float c[11]{};
        CHECK(CameraClipToPrevClip(ia, ib, c));
        const double offsets[4][3] = {{0.0, 0.0, 0.5}, {1.5, -0.8, 4.0}, {-6.0, 3.0, 25.0}, {40.0, -20.0, 120.0}};
        for (const auto& offset : offsets)
        {
            const double cosYaw = std::cos(now.yaw), sinYaw = std::sin(now.yaw);
            const double cosPitch = std::cos(now.pitch), sinPitch = std::sin(now.pitch);
            const double forward[3] = {sinYaw * cosPitch, sinPitch, cosYaw * cosPitch};
            const double right[3] = {cosYaw, 0.0, -sinYaw};
            const double world[3] = {now.x + forward[0] * offset[2] + right[0] * offset[0], now.y + forward[1] * offset[2] + offset[1],
                now.z + forward[2] * offset[2] + right[2] * offset[0]};
            double x = 0.0, y = 0.0, d = 0.0, px = 0.0, py = 0.0, pd = 0.0;
            UnityTestNdc(vpb, world, x, y, d);
            UnityTestNdc(vpa, world, px, py, pd);
            CHECK(d > 0.0 && d < 1.0);
            const double cw = c[8] * x + c[9] * y + c[10] * d + 1.0;
            CHECK(Close((c[0] * x + c[1] * y + c[2] * d + c[3]) / cw, px, 2e-4));
            CHECK(Close((c[4] * x + c[5] * y + c[6] * d + c[7]) / cw, py, 2e-4));
        }
    }
    // What is no camera: a product whose z does not follow w, a number that is not one, a bare projection (no view moves
    // the world), UnityPerCameraRare's four (a projection, its inverse, and two transforms), too short a buffer, or none.
    {
        std::vector<float> broken = first;
        broken[68 + 1 * 4 + 2] += 0.5f;   // the product's z row, y (by columns: column 1, row 2)
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        broken = first;
        broken[68 + 5] = std::numeric_limits<float>::quiet_NaN();
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        // unityview.3: a lens no game draws with (Subnautica's stale neighbours read as rows passed for a 179-degree
        // camera), and pixels three times taller than wide.
        broken = first;
        for (const uint32_t at : {68u + 1u, 68u + 5u, 68u + 9u, 68u + 13u}) broken[at] *= 0.005f;   // the y row
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        broken = first;
        for (const uint32_t at : {68u, 72u, 76u, 80u}) broken[at] *= 3.0f;   // the x row
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        double p[16], inverseP[16], v[16], inverseV[16];
        UnityTestProjection(before, w, h, true, p);
        CHECK(Invert4(p, inverseP));
        UnityTestView(before, v);
        CHECK(Invert4(v, inverseV));
        std::vector<float> rare(64, 0.0f);
        const double* const matrices[4] = {p, inverseP, v, inverseV};
        for (int which = 0; which < 4; ++which)
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column)
                    rare[size_t(which) * 16 + size_t(column) * 4 + size_t(row)] = float(matrices[which][row * 4 + column]);
        CHECK(!FindSceneCamera(rare.data(), 64, w, h).found);
        CHECK(!FindSceneCamera(first.data(), 80, w, h).found);   // ends before the product
        CHECK(!FindSceneCamera(nullptr, 92, w, h).found);
        CHECK(!FindSceneCamera(first.data(), uint32_t(first.size()), 0, h).found);
        float c[11]{};
        CHECK(!CameraClipToPrevClip(SceneCamera{}, a, c));
    }
}

// gamecam.1: a camera's turn on the picture (CameraTurnPixels), and the trust kept in the game's camera against the
// game's own vectors (CameraTrust).
void TestCameraTrust()
{
    {
        // Standing still: no move.
        const float still[11] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        CHECK(CameraTurnPixels(still, 1920, 1080) == 0.0);
        // A small turn about the vertical: the picture moves by 0.01 of NDC across at either end of the depth, 9.6 pixels.
        const float turn[11] = {1.0f, 0.0f, 0.0f, 0.01f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        CHECK(Close(CameraTurnPixels(turn, 1920, 1080), 9.6, 1e-3));
        // A step whose move grows with the depth: none at one end, so no turn.
        const float step[11] = {1.0f, 0.0f, 0.05f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        CHECK(CameraTurnPixels(step, 1920, 1080) == 0.0);
        // No output size, or a w at or below zero: nothing said.
        CHECK(CameraTurnPixels(turn, 0, 1080) == 0.0);
        const float behind[11] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -2.0f};
        CHECK(CameraTurnPixels(behind, 1920, 1080) == 0.0);
    }
    constexpr uint64_t texels = 100000;
    // The game's main camera, turning: off only where something moves of itself (2% of the vectors). Votes for it, a
    // round each 60, trusted all along.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 1800, 0, true));
        CHECK(trust.Trusted(201) && trust.allFor == 200 && trust.allAgainst == 0 && trust.rounds == 3 && trust.distrusts == 0);
    }
    // Standing still, the vectors and the camera agreeing: nothing tells (no votes).
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 100; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 0, 0, false));
        CHECK(trust.allFor == 0 && trust.allAgainst == 0 && trust.rounds == 0);
    }
    // Too few vectors of the game's to tell (under 5% of the output): no votes, however far off.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 100; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 4000, 4000, 0, false));
        CHECK(trust.allFor == 0 && trust.allAgainst == 0);
    }
    // Subnautica's plants: the game's vectors leave the camera's motion out on most of what has vectors, and the picture
    // backs the camera on a third of that. Votes for the camera.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 20000, 15000, 5000, true));
        CHECK(trust.Trusted(201) && trust.allFor == 200 && trust.allAgainst == 0 && trust.distrusts == 0);
    }
    // Not judged against the picture (no luma): no votes against however far off.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, false, texels, 90000, 85000, 0, false));
        CHECK(trust.Trusted(201) && trust.allAgainst == 0);
    }
    // A camera that is not the frame's (another view's, a frame late): off nearly everywhere the picture moved, the
    // picture not backing it. The 60th vote puts it out for 600 frames, in which nothing is counted; out again, it rests
    // 1200 frames.
    {
        CameraTrust trust;
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(!trust.Trusted(frame) && !trust.Trusted(frame + 599) && trust.Trusted(frame + 600) && trust.distrusts == 1);
        CHECK(!trust.Add(frame + 1, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.allAgainst == 60 && trust.rounds == 1);
        frame += 600;
        for (uint32_t vote = 1; vote < 60; ++vote, ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.restUntil == frame + 1200 && trust.distrusts == 2);
    }
    // Three votes in four against put it out; 44 of 60 do not. Two frames at once count twice.
    {
        CameraTrust trust;
        uint64_t frame = 1;
        for (uint32_t vote = 0; vote < 60; ++vote, ++frame)
        {
            if (vote < 44) trust.Add(frame, 1, true, texels, 90000, 85000, 500, false);
            else trust.Add(frame, 1, true, texels, 90000, 1800, 0, true);
        }
        CHECK(trust.Trusted(frame) && trust.rounds == 1 && trust.distrusts == 0);
        for (uint32_t vote = 0; vote < 29; ++vote, ++frame)
            CHECK(!trust.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false));
        CHECK(trust.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false));
        CHECK(!trust.Trusted(frame) && trust.rounds == 2 && trust.distrusts == 1);
    }
    // camtrust.1, Subnautica in quick back-and-forth movement (6 Dec): vectors on 18% of the output (hands, plants), 85%
    // of them off the camera, the picture backing it on none of those; the world's picture moved 4 steps a place and the
    // camera's motion explains it (moved/still 0.4). The world votes for it: never put out.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 2400};
        for (uint64_t frame = 1; frame <= 600; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.Trusted(601) && trust.allFor == 600 && trust.allAgainst == 0 && trust.distrusts == 0);
        CHECK(Close(trust.lastWorld, 0.4, 1e-9) && Close(trust.lastOff, 0.85, 1e-9));
    }
    // Standing still, the hands moving: the world's picture did not move (0.4 steps a place) and the camera's motion
    // left it so (moved/still 1). No votes either way.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 600, 600};
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.Trusted(201) && trust.allFor == 0 && trust.allAgainst == 0);
    }
    // Between backing and refuting (moved/still 0.85): no vote.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 5100};
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.allFor == 0 && trust.allAgainst == 0);
    }
    // Elden Ring's misread on gamecam.2: a camera that does not move while the picture does (moved == still) refutes
    // itself on the world, the vectors are off it: out at the 60th vote, as before.
    {
        CameraTrust trust;
        const CameraPicture world{200, 2000, 2000};
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 79000, 2000, false, world));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 79000, 2000, false, world));
        CHECK(trust.distrusts == 1 && Close(trust.lastWorld, 1.0, 1e-9));
    }
    // A camera that moves the world the wrong way (moved/still 1.5): out at the 60th vote.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 9000};
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.distrusts == 1);
    }
    // Too few places of the world (vectors nearly everywhere): the world does not speak, the vectors decide as before.
    // Two frames at once need twice the places.
    {
        CameraTrust trust;
        const CameraPicture few{40, 400, 100};
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 85000, 500, false, few));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 85000, 500, false, few));
        CHECK(trust.lastWorld < 0.0);
        CameraTrust pairs;
        const CameraPicture half{100, 1000, 250};
        for (frame = 1; frame < 30; ++frame)
            CHECK(!pairs.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false, half));
        CHECK(pairs.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false, half));
    }
    // Not judged: the world does not speak (no picture of the frame before), and nothing votes against.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 9000};
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, false, texels, 18000, 15300, 0, false, world));
        CHECK(trust.allAgainst == 0 && trust.lastWorld < 0.0);
    }
}

// layerview.1: [SceneFeed] LayerView, its opacity, and the encoding its colours are written in.
void TestLayerView()
{
    // Off unless asked; every key reads back as its view, the menu's indices are the views, past them is off.
    CHECK(Settings{}.layerView == LayerView::eOff && Settings{}.layerViewOpacity == 100u && Settings{}.layerViewHudless);
    CHECK(ParseLayerView(nullptr) == LayerView::eOff && ParseLayerView(L"") == LayerView::eOff
        && ParseLayerView(L"nonsense") == LayerView::eOff);
    CHECK(ParseLayerView(L"DEPTH") == LayerView::eDepth && ParseLayerView(L"vectors") == LayerView::eMotion
        && ParseLayerView(L"all") == LayerView::eGrid);
    for (uint32_t index = 0; index < kLayerViews; ++index) {
        CHECK(ParseLayerView(LayerViewKey(LayerView(index))) == LayerView(index));
        CHECK(LayerViewOf(index) == LayerView(index));
    }
    CHECK(LayerViewOf(kLayerViews) == LayerView::eOff && LayerViewOf(0xFFFFFFFFu) == LayerView::eOff);
    // The shader's panel numbers (compile-time constants: a CHECK would be C4127 under /W4 /WX).
    static_assert(uint32_t(LayerView::eDepth) == 1u && uint32_t(LayerView::eMotion) == 2u && uint32_t(LayerView::eCheck) == 3u
        && uint32_t(LayerView::eGrid) == 4u);
    // Opacity: missing or unreadable is the default, and it stays in its range.
    CHECK(LayerViewOpacity(0) == 100u && LayerViewOpacity(-5) == 100u);
    CHECK(LayerViewOpacity(1) == 10u && LayerViewOpacity(10) == 10u && LayerViewOpacity(55) == 55u);
    CHECK(LayerViewOpacity(100) == 100u && LayerViewOpacity(250) == 100u);
    // The chain's encoding: FP16 is scRGB whatever the colour space, 10-bit is PQ only when the chain was set to HDR10.
    CHECK(ViewEncodingFor(DXGI_FORMAT_R16G16B16A16_FLOAT, false) == ViewEncoding::eScRgb);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R16G16B16A16_FLOAT, true) == ViewEncoding::eScRgb);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R10G10B10A2_UNORM, true) == ViewEncoding::eHdr10);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R10G10B10A2_TYPELESS, true) == ViewEncoding::eHdr10);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R10G10B10A2_UNORM, false) == ViewEncoding::eSdr);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R8G8B8A8_UNORM, true) == ViewEncoding::eSdr);
    CHECK(ViewEncodingFor(DXGI_FORMAT_B8G8R8A8_UNORM, false) == ViewEncoding::eSdr);
    CHECK(Same(ViewEncodingName(ViewEncoding::eSdr), "sdr") && Same(ViewEncodingName(ViewEncoding::eScRgb), "scrgb")
        && Same(ViewEncodingName(ViewEncoding::eHdr10), "hdr10"));
}

void TestPrivateRuntime()
{
    constexpr auto selected = L"C:\\Game\\Mods\\Private";
    constexpr auto exe = L"C:\\Game\\Binaries\\Win64\\Title.exe";
    CHECK(DirectlyIn(L"c:\\game\\Mods\\PRIVATE\\sl.interposer.dll", selected));
    CHECK(!DirectlyIn(L"C:\\Game\\Mods\\Private2\\sl.interposer.dll", selected));
    CHECK(!DirectlyIn(L"C:\\Game\\Mods\\Private\\extra\\sl.interposer.dll", selected));
    CHECK(!DirectlyIn(L"C:\\Game\\Mods\\Private\\", selected));
    CHECK(!DirectlyIn(L"C:\\Game", selected));
    CHECK(!DirectlyIn(nullptr, selected));
    CHECK(PrivateRuntimeFile(L"c:\\game\\mods\\private", selected, exe, L"SL.Interposer.dll"));
    CHECK(PrivateRuntimeFile(selected, selected, exe, L"nvngx_dlssg.dll"));
    CHECK(!PrivateRuntimeFile(selected, selected, exe, L"libxess.dll"));
    CHECK(!PrivateRuntimeFile(L"C:\\Game\\Mods\\Private2", selected, exe, L"sl.interposer.dll"));
    CHECK(!PrivateRuntimeFile(L"C:\\Game", L"C:\\Game", exe, L"nvngx_dlssg.dll"));
    CHECK(!PrivateRuntimeFile(L"C:\\Game\\Binaries\\Win64", L"C:\\Game\\Binaries\\Win64", exe, L"sl.interposer.dll"));
}

// optiinput.1: OptiScaler's FG input. The gate's refusals in order, the seat's name, and generation after
// kOptiFramesBeforeOn presents in a row with inputs, off for any present without them.
void TestOptiScaler()
{
    CHECK(Same(OptiScalerRefusal(false, false, false), "optiscaler"));
    CHECK(Same(OptiScalerRefusal(false, true, true), "optiscaler"));
    CHECK(Same(OptiScalerRefusal(true, false, true), "optiscaler_no_fg_input"));
    CHECK(PlainOptiPresentation(L"NoFG", L"NoFG"));
    CHECK(PlainOptiPresentation(L"", L"auto"));
    CHECK(!PlainOptiPresentation(L"Plugin", L"NoFG"));
    CHECK(!PlainOptiPresentation(L"DLSSG", L"NoFG"));
    CHECK(!PlainOptiPresentation(L"NoFG", L"XeFG"));
    CHECK(!PlainOptiPresentation(nullptr, L"auto"));
    const auto stock = ChooseOptiRoute(true, true, false, false, true, true, true);
    CHECK(stock.independent && !*stock.refusal);
    const auto paired = ChooseOptiRoute(true, true, true, true, true, false, false);
    CHECK(!paired.independent && !*paired.refusal);
    CHECK(ChooseOptiRoute(true, true, true, false, true, true, true).independent);
    CHECK(Same(ChooseOptiRoute(true, true, false, false, false, true, true).refusal, "optiscaler_no_fg_input"));
    CHECK(Same(ChooseOptiRoute(true, true, false, false, true, false, true).refusal, "optiscaler_fg_conflict"));
    CHECK(Same(ChooseOptiRoute(true, true, false, false, true, true, false).refusal, "optiscaler_ngx_unavailable"));
    CHECK(Same(ChooseOptiRoute(true, false, false, false, true, true, true).refusal, "optiscaler"));
    CHECK(Same(ChooseOptiRoute(false, true, false, false, true, true, true).refusal, "optiscaler"));
    CHECK(Same(OptiScalerRefusal(true, true, false), "optiscaler_input_not_selected"));
    CHECK(Same(OptiScalerRefusal(true, true, true), ""));
    CHECK(PendingOptiRegistration(OptiScalerRefusal(false, false, false)));
    CHECK(PendingOptiRegistration(OptiScalerRefusal(true, false, true)));
    CHECK(!PendingOptiRegistration(OptiScalerRefusal(true, true, false)));
    CHECK(!PendingOptiRegistration(OptiScalerRefusal(true, true, true)));
    for (const char* refusal : {"anti_cheat", "census", "switched_off", "game_inputs_loaded", "game_inputs_on_disk", "exception"})
        CHECK(!PendingOptiRegistration(refusal));
    CHECK(Same(SeatName(Seat::eOptiScaler), "optiscaler"));
    // ChooseSeat never picks it: OptiScaler's route is decided by the gate, not by the generators.
    for (bool dlssg : {false, true})
        for (bool xemfg : {false, true}) {
            SeatInputs in;
            in.dlssgReady = dlssg;
            in.xemfgReady = xemfg;
            CHECK(ChooseSeat(in).seat != Seat::eOptiScaler);
        }

    OptiGenerate generate;
    for (uint32_t i = 1; i < kOptiFramesBeforeOn; ++i) CHECK(!generate.Update(true));
    CHECK(generate.Update(true));
    CHECK(generate.Update(true));
    CHECK(!generate.Update(false));
    // After a present without inputs the count starts again.
    for (uint32_t i = 1; i < kOptiFramesBeforeOn; ++i) CHECK(!generate.Update(true));
    CHECK(generate.Update(true));
}

void TestGeneratorDepth()
{
    constexpr GeneratorDepth::Layout grid{1920, 1080, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM, false};
    // The provider keys its context on output shape, format and inversion. Keep the
    // first two fixed, as in SWORN and WARRIORS, and count changes in the third.
    for (bool inverted : {false, true}) {
        GeneratorDepth stream;
        const DepthDirection real{true, inverted}, opposite{true, !inverted};
        uint64_t frame = 0;
        const auto next = [&](bool depth, DepthDirection direction) {
            return stream.Update(++frame, grid, false, depth, direction);
        };
        CHECK(!next(true, real).hold);
        unsigned changes = 0;
        bool last = inverted;
        for (unsigned i = 0; i < 600; ++i) {
            const bool hasDepth = (i & 1) != 0;
            // Junk metadata on the retained allocation may never vote.
            const auto step = next(hasDepth, hasDepth ? real : opposite);
            CHECK(step.bridge && !step.hold && !step.reset);
            CHECK(step.blank.known != hasDepth);
            const bool direction = hasDepth ? real.reversed : step.blank.reversed;
            if (direction != last) ++changes;
            last = direction;
        }
        CHECK(changes == 0);
        CHECK(next(true, opposite).hold);
        CHECK(!next(true, real).hold);
        CHECK(next(true, {}).hold);
        CHECK(next(true, opposite).hold);
        CHECK(next(false, {}).blank.reversed == inverted);
        CHECK(next(true, opposite).hold);  // the gap broke confirmation
        const auto switched = next(true, opposite);
        CHECK(!switched.hold && switched.reset);
        CHECK(!next(true, opposite).reset);
        for (unsigned i = 0; i < GeneratorDepth::kShortGap + 4; ++i) {
            const auto gap = next(false, real);
            CHECK(!gap.hold && gap.blank.known && gap.blank.reversed == opposite.reversed);
            CHECK(gap.bridge == (i < GeneratorDepth::kShortGap));
            CHECK(gap.reset == (i == GeneratorDepth::kShortGap));
        }
        CHECK(!next(true, opposite).bridge);
        CHECK(!stream.Update(++frame, grid, true, false, {}).blank.known);
        CHECK(!next(true, real).hold);
        auto resized = grid;
        resized.width /= 2;
        CHECK(!stream.Update(++frame, resized, false, false, {}).blank.known);
        CHECK(!next(true, real).hold);
        frame += 2;
        CHECK(!next(false, {}).blank.known);
        CHECK(!next(true, real).hold);
        auto changed = grid;
        changed.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        CHECK(!stream.Update(++frame, changed, false, false, {}).blank.known);
        stream = {};
        CHECK(!next(false, real).blank.known);
    }
    std::printf("FG depth: 600 alternating frames per convention, no inversion changes, switches and resets checked\n");
}

// Row-major 4 x 4 product, for row vectors.
void Multiply(const float a[16], const float b[16], double out[16])
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += double(a[r * 4 + k]) * double(b[k * 4 + c]);
            out[r * 4 + c] = sum;
        }
}

bool NearIdentity(const double m[16], double tolerance)
{
    for (int i = 0; i < 16; ++i)
        if (std::fabs(m[i] - ((i % 5 == 0) ? 1.0 : 0.0)) > tolerance) return false;
    return true;
}

// The camera both routes send (camera_matrix.h): the composer's fit as a row-major ClipToPrevClip and its inverse, the
// mirror for screen copies, a fit with no inverse refused, and the synthetic projection with its inverse.
void TestCameraMatrix()
{
    namespace camera = scene_feed::camera_matrix;
    // x' = (1.01 x + 0.002 y + 0.01) / w, y' = (-0.003 x + 0.99 y - 0.02) / w, w = 0.0005 x - 0.0004 y + 1.
    const float fit[11] = {1.01f, 0.002f, 0.0f, 0.01f, -0.003f, 0.99f, 0.0f, -0.02f, 0.0005f, -0.0004f, 0.0f};
    float to[16]{}, from[16]{};
    CHECK(camera::FittedCamera(fit, false, to, from));
    // Transposed: row r of the stored matrix is column r of the fit's (column vectors) matrix; z' = d.
    CHECK(Close(to[0], 1.01) && Close(to[4], 0.002) && Close(to[12], 0.01));
    CHECK(Close(to[1], -0.003) && Close(to[5], 0.99) && Close(to[13], -0.02));
    CHECK(Close(to[3], 0.0005, 1e-6) && Close(to[7], -0.0004, 1e-6) && Close(to[15], 1.0));
    CHECK(Close(to[10], 1.0) && Close(to[2], 0.0) && Close(to[14], 0.0));
    double product[16]{};
    Multiply(to, from, product);
    CHECK(NearIdentity(product, 1e-5));
    // A point moved the way the fit says, as a row vector: (x y d 1) * M, then divided by w.
    {
        const double x = 0.25, y = -0.5, d = 0.7;
        const double px = x * to[0] + y * to[4] + d * to[8] + to[12];
        const double py = x * to[1] + y * to[5] + d * to[9] + to[13];
        const double pw = x * to[3] + y * to[7] + d * to[11] + to[15];
        const double w = 0.0005 * x - 0.0004 * y + 1.0;
        CHECK(Close(px / pw, (1.01 * x + 0.002 * y + 0.01) / w, 1e-6));
        CHECK(Close(py / pw, (-0.003 * x + 0.99 * y - 0.02) / w, 1e-6));
    }
    // Screen copies: S M S with S = diag(1, -1, 1, 1), so the entries with exactly one index 1 change sign.
    float screen[16]{}, screenFrom[16]{};
    CHECK(camera::FittedCamera(fit, true, screen, screenFrom));
    bool mirrored = true;
    for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 4; ++k)
            mirrored = mirrored && Close(screen[r * 4 + k], ((r == 1) != (k == 1) ? -1.0 : 1.0) * to[r * 4 + k], 1e-7);
    CHECK(mirrored);
    Multiply(screen, screenFrom, product);
    CHECK(NearIdentity(product, 1e-5));
    // No inverse: nothing is written as a camera motion.
    const float flat[11]{};
    CHECK(!camera::FittedCamera(flat, false, to, from));

    for (bool inverted : {false, true}) {
        for (float fov : {camera::kVerticalFov, 1.2f, 0.0f}) {
            // 0: out of range, the stand-in, as xemfg_standalone::Projection takes a camera it does not know
            float viewToClip[16]{}, clipToView[16]{}, reference[16]{};
            CHECK(camera::Projection(16.0f / 9.0f, fov, inverted, viewToClip, clipToView));
            if (fov > 0.0f) xemfg_standalone::Projection(16.0f / 9.0f, camera::kNear, camera::kFar, fov, inverted, reference);
            else xemfg_standalone::Projection(16.0f / 9.0f, 0.0f, 0.0f, 0.0f, inverted, reference);
            bool same = true;
            for (int i = 0; i < 16; ++i) same = same && viewToClip[i] == reference[i];
            CHECK(same);
            CHECK(viewToClip[11] == 1.0f);   // left handed: w = +z
            CHECK(Close(viewToClip[5], 1.0 / std::tan(0.5 * double(fov > 0.0f ? fov : camera::kVerticalFov)), 1e-5));
            Multiply(viewToClip, clipToView, product);
            CHECK(NearIdentity(product, 1e-4));
        }
    }
}

int main()
{
    TestSettings();
    TestSeats();
    TestSeatsBehindStreamline();
    TestFullscreenEmulation();
    TestPlanOutput();
    TestFromSoftScreen();
    TestFromSoftRtti();
    TestFromSoftLists();
    TestListedModeSize();
    TestFormats();
    TestSceneSized();
    TestDepthPicker();
    TestDepthDirection();
    TestSegmentCapture();
    TestHypotheses();
    TestDecode();
    TestAuditProves();
    TestAuditStillFrames();
    TestAuditRejects();
    TestAuditLosesProof();
    TestAuditCarry();
    TestAuditReproves();
    TestAuditRetries();
    TestAuditWayUp();
    TestMirrorReadings();
    TestOrientation();
    TestDecideFlip();
    TestDecide();
    TestDlssQuality();
    TestDlssMode();
    TestOptiRatio();
    TestSceneEvent();
    TestSceneGiveUp();
    TestResolutionReady();
    TestScaleRecovery();
    TestDlssMotion();
    TestJitter();
    TestDlssGate();
    TestDlssGateHold();
    TestDynamicHistory();
    TestGameEffects();
    TestComputeEffects();
    TestSceneRegion();
    TestDlssGateGameTaa();
    TestConsoleVariables();
    TestGameJitter();
    TestRefindGameJitter();
    TestUnrealView();
    TestSceneCamera();
    TestCameraTrust();
    TestGeneratorLens();
    TestTaaOutputs();
    TestLayerView();
    TestPrivateRuntime();
    TestOptiScaler();
    TestGeneratorDepth();
    TestCameraMatrix();
    TestPresentPace();
    if (gFailures)
    {
        std::printf("live policy: %d failed\n", gFailures);
        return 1;
    }
    std::printf("live policy: all passed\n");
    return 0;
}
