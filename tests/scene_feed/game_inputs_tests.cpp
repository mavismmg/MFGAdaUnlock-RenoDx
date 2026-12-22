// V1.8 game inputs: the decisions of the tap and the feed's declared readings that need no graphics API
// (source/native/game_inputs/game_inputs_policy.h, game_inputs_abi.h; scene_feed/live_policy.h BuildDeclaredHypotheses).
// Built /W4 /WX, C++20, with source/native on the include path; no D3D. Exit code 0 when everything passed.
#include "game_inputs/game_inputs_abi.h"
#include "game_inputs/game_inputs_policy.h"
#include "game_inputs/game_inputs_vk.h"
#include "scene_feed/live_policy.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace
{
int gFailures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); ++gFailures; } } while (false)

bool Close(double a, double b, double tolerance = 1e-4) { return std::fabs(a - b) <= tolerance; }
bool Same(const char* a, const char* b) { return std::strcmp(a, b) == 0; }

void TestRuntimes()
{
    using game_inputs::Runtime;
    CHECK(Same(game_inputs::RuntimeName(Runtime::eFsr), "fsr"));
    CHECK(Same(game_inputs::RuntimeName(Runtime::eXess11), "xess_d3d11"));
    CHECK(Same(game_inputs::RuntimeName(Runtime::eXefg), "xefg"));
    CHECK(Same(game_inputs::RuntimeName(Runtime(99)), "none"));
    CHECK(game_inputs::Replaceable(Runtime::eFsr) && game_inputs::Replaceable(Runtime::eFsr2) && game_inputs::Replaceable(Runtime::eXess));
    CHECK(!game_inputs::Replaceable(Runtime::eDlss));   // the game's own DLSS is never replaced
    CHECK(!game_inputs::Replaceable(Runtime::eFsrFg) && game_inputs::FrameGeneration(Runtime::eFsrFg));
    CHECK(game_inputs::FrameGeneration(Runtime::eXefg) && !game_inputs::FrameGeneration(Runtime::eXess));
}

void TestStates()
{
    uint32_t state = 0;
    CHECK(game_inputs::FfxState(1u << 2, state) && state == 0x40);          // COMPUTE_READ
    CHECK(game_inputs::FfxState(1u << 1, state) && state == 0x8);           // UNORDERED_ACCESS
    CHECK(game_inputs::FfxState((1u << 2) | (1u << 3), state) && state == 0xC0);
    CHECK(game_inputs::FfxState(1u << 7, state) && state == 0x0);           // PRESENT
    CHECK(!game_inputs::FfxState(1u << 12, state));
    CHECK(game_inputs::Fsr2State(1u << 1, state) && state == 0x40);         // FSR 2's COMPUTE_READ
    CHECK(game_inputs::Fsr2State(1u << 0, state) && state == 0x8);
    CHECK(game_inputs::Fsr2State((1u << 2) | (1u << 1), state) && state == 0xAC3);
    CHECK(!game_inputs::Fsr2State(1u << 7, state));
    CHECK(game_inputs::ComputeReadable(0x40) && game_inputs::ComputeReadable(0xC0) && game_inputs::ComputeReadable(0xAC3));
    CHECK(!game_inputs::ComputeReadable(0x80) && !game_inputs::ComputeReadable(0x8));
    // Back to the FidelityFX API's names, for a present callback.
    for (const uint32_t d3d12 : {0x8u, 0x40u, 0x80u, 0xC0u, 0x800u, 0x400u, 0x4u}) {
        uint32_t back = 0;
        CHECK(game_inputs::FfxState(game_inputs::FfxStateOf(d3d12), back) && back == d3d12);
    }
    CHECK(game_inputs::FfxStateOf(0x0) == 1u);   // COMMON (PRESENT shares the value)
}

void TestFormats()
{
    using namespace game_inputs::format;
    CHECK(game_inputs::TypedColor(kR16G16B16A16Typeless) == kR16G16B16A16Float);
    CHECK(game_inputs::TypedColor(kR16G16Typeless) == kR16G16Float);
    CHECK(game_inputs::TypedColor(kR11G11B10Float) == kR11G11B10Float);
    CHECK(game_inputs::DepthRead(kD32Float) == kR32Float && game_inputs::DepthRead(kR32Float) == kR32Float);
    CHECK(game_inputs::DepthRead(kD24UnormS8) == kR24UnormX8Typeless);
    CHECK(game_inputs::DepthRead(kR16G16Float) == 0);
    CHECK(game_inputs::DepthFamily(kD32Float) == kR32Typeless && game_inputs::DepthFamily(kR32Float) == kR32Typeless);
    CHECK(game_inputs::DepthFamily(kD32FloatS8X24) == kR32G8X24Typeless);
    CHECK(game_inputs::FfxSurfaceFormat(kR8G8B8A8Unorm) == 10 && game_inputs::FfxSurfaceFormat(kB8G8R8A8Unorm) == 14);
    CHECK(game_inputs::FfxSurfaceFormat(kR10G10B10A2Unorm) == 17 && game_inputs::FfxSurfaceFormat(kR16G16B16A16Float) == 4);
    CHECK(game_inputs::FfxSurfaceFormat(kR16G16B16A16Typeless) == 30);   // after the enumeration's gap
    CHECK(game_inputs::FfxSurfaceFormat(kR32Float) == 0);
    // The policy's numbers are DXGI's.
    static_assert(kR16G16B16A16Float == uint32_t(DXGI_FORMAT_R16G16B16A16_FLOAT) && kR11G11B10Float == uint32_t(DXGI_FORMAT_R11G11B10_FLOAT));
    static_assert(kD24UnormS8 == uint32_t(DXGI_FORMAT_D24_UNORM_S8_UINT) && kB8G8R8A8Typeless == uint32_t(DXGI_FORMAT_B8G8R8A8_TYPELESS));
    static_assert(kR32FloatX8X24Typeless == uint32_t(DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) && kD16Unorm == uint32_t(DXGI_FORMAT_D16_UNORM));
    static_assert(kR8G8B8A8Unorm == uint32_t(DXGI_FORMAT_R8G8B8A8_UNORM) && kR32Typeless == uint32_t(DXGI_FORMAT_R32_TYPELESS));
}

void TestScalesAndSizes()
{
    float x = 0, y = 0;
    game_inputs::XessPixelScale(2.0f, 3.0f, false, 1920, 1080, x, y);
    CHECK(x == 2.0f && y == 3.0f);
    game_inputs::XessPixelScale(1.0f, 1.0f, true, 1920, 1080, x, y);   // NDC, y up -> pixels, y down
    CHECK(Close(x, 960.0) && Close(y, -540.0));
    CHECK(game_inputs::UsableScale(1.0f, -1.0f) && game_inputs::UsableScale(-1920.0f, -1080.0f));
    CHECK(!game_inputs::UsableScale(0.0f, 1.0f) && !game_inputs::UsableScale(NAN, 1.0f) && !game_inputs::UsableScale(1.0f, INFINITY));
    game_inputs::Extent e = game_inputs::MotionExtent(false, 1280, 720, 2560, 1440, 2560, 1440);
    CHECK(e.width == 1280 && e.height == 720);
    e = game_inputs::MotionExtent(true, 1280, 720, 2560, 1440, 2560, 1440);
    CHECK(e.width == 2560 && e.height == 1440);
    e = game_inputs::MotionExtent(true, 1280, 720, 2560, 1440, 1920, 1080);   // the texture is smaller: as far as it goes
    CHECK(e.width == 1920 && e.height == 1080);
    CHECK(game_inputs::LooksDisplayResolution(2560, 1280, 2560) && !game_inputs::LooksDisplayResolution(1280, 1280, 2560));
    CHECK(!game_inputs::LooksDisplayResolution(2560, 2560, 2560));        // native: no telling, render size
    CHECK(game_inputs::FitsTexture(1280, 720, 2560, 1440) && !game_inputs::FitsTexture(2561, 720, 2560, 1440));
    CHECK(!game_inputs::FitsTexture(0, 720, 2560, 1440));
}

// Where a world point lies in a camera's NDC (x, y up) and stored depth.
bool Project(const game_inputs::Camera& camera, const double point[3], double& x, double& y, double& d)
{
    const double v[4] = {point[0], point[1], point[2], 1.0};
    double viewProjection[16];
    game_inputs::Multiply(camera.view, camera.projection, viewProjection);
    double clip[4] = {0, 0, 0, 0};
    for (int c = 0; c < 4; ++c)
        for (int k = 0; k < 4; ++k) clip[c] += v[k] * viewProjection[k * 4 + c];
    if (!(clip[3] > 1e-9)) return false;
    x = clip[0] / clip[3];
    y = clip[1] / clip[3];
    d = clip[2] / clip[3];
    return true;
}

void TestCameraFromAxes()
{
    const float up[3] = {0, 1, 0}, right[3] = {1, 0, 0}, forward[3] = {0, 0, 1};
    const float before[3] = {0.0f, 0.0f, 0.0f}, now[3] = {0.4f, -0.1f, 0.3f};
    for (const bool inverted : {false, true})
        for (const bool infinite : {false, true}) {
            game_inputs::Camera a, b;
            CHECK(game_inputs::CameraFromAxes(before, up, right, forward, 1.0f, 16.0f / 9.0f, 0.1f, 1000.0f, inverted, infinite, a));
            CHECK(game_inputs::CameraFromAxes(now, up, right, forward, 1.0f, 16.0f / 9.0f, 0.1f, 1000.0f, inverted, infinite, b));
            // Depth runs the declared way: near is 1 when inverted, 0 when not.
            const double nearPoint[3] = {0.0, 0.0, 0.1}, farPoint[3] = {0.0, 0.0, 500.0};
            double x = 0, y = 0, dNear = 0, dFar = 0;
            CHECK(Project(a, nearPoint, x, y, dNear) && Project(a, farPoint, x, y, dFar));
            CHECK(inverted ? (Close(dNear, 1.0, 1e-3) && dFar < dNear) : (Close(dNear, 0.0, 1e-3) && dFar > dNear));
            float c[11]{};
            CHECK(game_inputs::ClipToPrevClip(b, a, c));
            const double points[3][3] = {{1.0, 0.5, 8.0}, {-2.0, -1.0, 20.0}, {0.3, 0.2, 3.0}};
            for (const auto& point : points) {
                double xNow = 0, yNow = 0, dNow = 0, xBefore = 0, yBefore = 0, dBefore = 0;
                CHECK(Project(b, point, xNow, yNow, dNow) && Project(a, point, xBefore, yBefore, dBefore));
                float px = 0, py = 0;
                CHECK(game_inputs::ApplyClipToPrevClip(c, float(xNow), float(yNow), float(dNow), px, py));
                CHECK(Close(px, xBefore, 2e-3) && Close(py, yBefore, 2e-3));
            }
        }
    // A turn: the camera yawed 5 degrees between the frames.
    const double turn = 5.0 * 3.14159265358979323846 / 180.0;
    const float turnedRight[3] = {float(std::cos(turn)), 0.0f, float(-std::sin(turn))};
    const float turnedForward[3] = {float(std::sin(turn)), 0.0f, float(std::cos(turn))};
    game_inputs::Camera a, b;
    CHECK(game_inputs::CameraFromAxes(before, up, right, forward, 1.2f, 1.5f, 0.1f, 500.0f, true, true, a));
    CHECK(game_inputs::CameraFromAxes(before, up, turnedRight, turnedForward, 1.2f, 1.5f, 0.1f, 500.0f, true, true, b));
    float c[11]{};
    CHECK(game_inputs::ClipToPrevClip(b, a, c));
    const double point[3] = {2.0, 1.0, 30.0};
    double xNow = 0, yNow = 0, dNow = 0, xBefore = 0, yBefore = 0, dBefore = 0;
    CHECK(Project(b, point, xNow, yNow, dNow) && Project(a, point, xBefore, yBefore, dBefore));
    float px = 0, py = 0;
    CHECK(game_inputs::ApplyClipToPrevClip(c, float(xNow), float(yNow), float(dNow), px, py));
    CHECK(Close(px, xBefore, 2e-3) && Close(py, yBefore, 2e-3));
    // Lenses and axes no camera has.
    const float bad[3] = {NAN, 0.0f, 0.0f};
    CHECK(!game_inputs::CameraFromAxes(bad, up, right, forward, 1.0f, 1.5f, 0.1f, 100.0f, false, false, a));
    CHECK(!game_inputs::CameraFromAxes(before, up, right, forward, 0.0f, 1.5f, 0.1f, 100.0f, false, false, a));
    CHECK(!game_inputs::CameraFromAxes(before, up, right, forward, 1.0f, 1.5f, 0.0f, 100.0f, false, false, a));
    game_inputs::Camera unknown;
    CHECK(!game_inputs::ClipToPrevClip(unknown, a, c));
}

void TestCameraFromMatrices()
{
    // A view that moved the camera by (1, 2, 3) and a left-handed perspective, row vectors, as XeFG's constants hold them.
    float view[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -1, -2, -3, 1};
    float projection[16] = {1.5f, 0, 0, 0, 0, 2.0f, 0, 0, 0, 0, 0.0f, 1.0f, 0, 0, 0.1f, 0};
    game_inputs::Camera camera;
    CHECK(game_inputs::CameraFromMatrices(view, projection, camera) && camera.known);
    CHECK(Close(camera.view[12], -1.0) && Close(camera.projection[11], 1.0));
    // The two in each other's slot (Witcher's): taken the other way round.
    game_inputs::Camera swapped;
    CHECK(game_inputs::CameraFromMatrices(projection, view, swapped) && swapped.known);
    CHECK(Close(swapped.view[12], -1.0) && Close(swapped.projection[11], 1.0));
    // Neither a view nor a projection.
    float garbage[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    CHECK(!game_inputs::CameraFromMatrices(garbage, projection, camera) && !camera.known);
    float notNumber[16] = {NAN, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    CHECK(!game_inputs::CameraFromMatrices(notNumber, projection, camera));
}

void TestDeclaredReadings()
{
    using namespace scene_feed::live_policy;
    Hypothesis set[kMaxHypotheses]{};
    const uint32_t count = BuildDeclaredHypotheses(DXGI_FORMAT_R16G16_FLOAT, -1280.0f, 720.0f, set);
    CHECK(count == 8 + 24);   // the declared eight, then the float format's 24 within the 32
    CHECK(set[0].declared && !set[0].flipped && set[0].signX == 1 && set[0].signY == 1);
    CHECK(set[4].declared && set[4].flipped);
    CHECK(!set[8].declared);
    // The declared reading decodes as declared: pixels = stored x scale, whatever the texture's size.
    Decode decode = DecodeOf(set[0], 1280, 720);
    CHECK(Close(decode.scaleX, -1280.0) && Close(decode.scaleY, 720.0) && decode.biasX == 0.0f && !decode.marker);
    decode = DecodeOf(set[1], 1280, 720);   // its signs turned
    CHECK(Close(decode.scaleX, 1280.0) && Close(decode.scaleY, -720.0));
    // A generic reading is as before (factor 1).
    decode = DecodeOf(Hypothesis{Bias::eNone, Units::eUv, 1, 1}, 1920, 1080);
    CHECK(Close(decode.scaleX, 1920.0) && Close(decode.scaleY, 1080.0));
    // The scale follows the frame's declaration; generic readings keep theirs.
    SetDeclaredScale(set, count, 2.0f, -2.0f);
    CHECK(set[0].factorX == 2.0f && set[7].factorY == -2.0f && set[8].factorX == 1.0f);
    char text[32]{};
    DescribeHypothesis(set[0], text, sizeof(text));
    CHECK(Same(text, "game/x+/y+"));
    DescribeHypothesis(set[7], text, sizeof(text));
    CHECK(Same(text, "game/x-/y+/flip"));
    // A declared reading's mirror partners are declared readings.
    uint32_t partners[2]{};
    const uint32_t found = FlipPartners(set, count, 0, partners);
    CHECK(found == 2 && set[partners[0]].declared && set[partners[1]].declared && set[partners[0]].flipped);
    // A format no generic reading knows (a game's four-channel float vectors) keeps the declared eight.
    CHECK(BuildDeclaredHypotheses(DXGI_FORMAT_R16G16B16A16_FLOAT, 1.0f, 1.0f, set) == 8);
    CHECK(TypedVelocityFormat(DXGI_FORMAT_R16G16_TYPELESS) == DXGI_FORMAT_R16G16_FLOAT);
    CHECK(TypedVelocityFormat(DXGI_FORMAT_R16G16B16A16_FLOAT) == DXGI_FORMAT_R16G16B16A16_FLOAT);
    CHECK(TypedVelocityFormat(DXGI_FORMAT_R11G11B10_FLOAT) == DXGI_FORMAT_UNKNOWN);
    // The proof the audit starts from: the declared reading, carried as proven.
    Audit audit;
    BuildDeclaredHypotheses(DXGI_FORMAT_R16G16_FLOAT, 1.0f, 1.0f, set);
    audit.Carry(count, set, 0, false);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 0);

    // V1.8.1: vectors next to zero under a still camera, while a menu opens over the scene: no reading differs from
    // "nothing moved", and the declaration stands however long that lasts.
    AuditPair menu;
    menu.samples = 4000;
    menu.still = 40000;
    for (uint32_t i = 0; i < count; ++i) menu.warped[i] = menu.still + (i % 2 ? 300u : 0u) - (i % 3 ? 200u : 0u);
    for (uint32_t pair = 0; pair < 4 * kRejectAuditPairs; ++pair) audit.Add(menu, false);
    CHECK(audit.State() == AuditState::eProven && audit.Losses() == 0 && audit.Rejections() == 0);
    CHECK(audit.Skipped() == 4 * kRejectAuditPairs);
    // The same pairs while the camera moves: the vectors missed it, and the watch takes the proof back.
    AuditPair missed = menu;
    for (uint32_t i = 0; i < count; ++i) missed.warped[i] = missed.still;
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair) audit.Add(missed, true);
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 1);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair) audit.Add(missed, true);
    CHECK(audit.State() == AuditState::eRejected);
    // A declared reading that is wrong costs more than "nothing moved": that is evidence, camera fit or not.
    audit.Carry(count, set, 0, false);
    AuditPair wrong = missed;
    for (uint32_t i = 0; i < count; ++i) wrong.warped[i] = wrong.still * 3 / 2;
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair) audit.Add(wrong, false);
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 1);
    // Readings found by trial keep the old rule: such a texture gives way to the next candidate.
    audit.Start(count);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair) audit.Add(missed, false);
    CHECK(audit.State() == AuditState::eRejected);
}

void TestTakeover()
{
    game_inputs::TakeoverInputs in;
    CHECK(Same(game_inputs::TakeoverRefusal(in), "switched_off"));
    in.switchOn = true;
    CHECK(Same(game_inputs::TakeoverRefusal(in), "feed_off"));
    in.feedWanted = true;
    CHECK(Same(game_inputs::TakeoverRefusal(in), "not_d3d12"));
    in.d3d12 = true;
    CHECK(Same(game_inputs::TakeoverRefusal(in), "no_dlssg_seat"));
    in.dlssgSeat = true;
    CHECK(game_inputs::TakeoverRefusal(in) == nullptr);
}

void TestAbi()
{
    namespace ffx = game_inputs::abi::ffx;
    // A description chain as a game builds it: the upscale dispatch first, an extension after.
    ffx::DispatchUpscale upscale{};
    upscale.header.type = ffx::kDispatchUpscale;
    ffx::Header extension{};
    extension.type = 0x12345u;
    upscale.header.next = &extension;
    CHECK(upscale.header.next->type == 0x12345u);
    static_assert((ffx::kCreateSwapChainForHwndDx12 & ffx::kEffectMask) == ffx::kEffectSwapChainDx12);
    static_assert((ffx::kDispatchFrameGenerationPrepare & ffx::kEffectMask) == ffx::kEffectFrameGeneration);
    static_assert(sizeof(game_inputs::abi::fsr2::Resource) == 184 && sizeof(game_inputs::abi::fsr3::Resource) == 176);
}

// V1.8.1: a game's XeSS call on Vulkan.
void TestXessVk()
{
    using namespace game_inputs;
    abi::xess::VkExecuteParams p{};
    XessSetup setup;
    CallVk call;
    p.velocity.view = 21;
    p.velocity.image = 22;
    p.velocity.format = 83;                     // VK_FORMAT_R16G16_SFLOAT
    p.velocity.width = 2560;
    p.velocity.height = 1440;
    p.output.width = 3840;
    p.output.height = 2160;
    p.inputWidth = 1920;
    p.inputHeight = 1080;
    CHECK(Same(ReadXessVk(p, setup, call), "no_depth"));     // allowed by XeSS with display-size vectors
    p.depth = p.velocity;
    p.depth.view = 11;
    p.depth.image = 12;
    p.depth.format = 126;                       // VK_FORMAT_D32_SFLOAT
    p.jitterOffsetX = 0.25f;
    p.jitterOffsetY = -0.5f;
    p.resetHistory = 1;
    CHECK(ReadXessVk(p, setup, call) == nullptr);
    CHECK(call.runtime == Runtime::eXess && !call.flagsKnown && call.reset && call.jitterX == 0.25f && call.jitterY == -0.5f);
    CHECK(call.depth.view == 11 && call.depth.image == 12 && call.depth.format == 126 && call.motion.view == 21 && call.motion.image == 22);
    CHECK(call.renderWidth == 1920 && call.renderHeight == 1080 && call.motionWidth == 1920 && call.motionHeight == 1080);
    CHECK(call.outputWidth == 3840 && call.outputHeight == 2160 && call.motionScaleX == 1.0f && call.motionScaleY == 1.0f);

    // NDC vectors ([-1, 1], y up) at the render size, reversed depth.
    setup.known = true;
    setup.flags = abi::xess::kNdcVelocity | abi::xess::kInvertedDepth;
    CHECK(ReadXessVk(p, setup, call) == nullptr && call.flagsKnown && call.inverted && !call.displayMotion);
    CHECK(Close(call.motionScaleX, 960.0) && Close(call.motionScaleY, -540.0));

    // Display-size vectors need a texture of that size; XeSS's own output size stands over the texture's.
    setup.flags = abi::xess::kHighResMv | abi::xess::kJitteredMv;
    setup.outputWidth = 2560;
    setup.outputHeight = 1440;
    setup.scaleX = -2.0f;
    CHECK(ReadXessVk(p, setup, call) == nullptr && call.displayMotion && call.jitteredMotion && !call.inverted);
    CHECK(call.motionWidth == 2560 && call.motionHeight == 1440 && call.renderWidth == 1920 && call.motionScaleX == -2.0f);
    setup.outputWidth = 3840;
    CHECK(Same(ReadXessVk(p, setup, call), "size"));

    setup = XessSetup{};
    p.inputDepthBase.x = 8;
    CHECK(Same(ReadXessVk(p, setup, call), "offset_part"));
    p.inputDepthBase.x = 0;
    setup.scaleY = 0.0f;
    CHECK(Same(ReadXessVk(p, setup, call), "scale"));
    setup.scaleY = 1.0f;
    p.inputWidth = 0;
    CHECK(Same(ReadXessVk(p, setup, call), "size"));
    p.inputWidth = 1920;
    p.velocity.view = 0;
    CHECK(Same(ReadXessVk(p, setup, call), "no_vectors"));
}

// V1.8.1: a game's FSR call on Vulkan, through the FidelityFX API and through FSR 2's own DLL.
void TestFsrVk()
{
    using namespace game_inputs;
    namespace ffx = abi::ffx;
    int commands = 0, depth = 0, motion = 0;    // stand-ins for handles; only their addresses are read
    const auto number = [](const void* handle) { return uint64_t(reinterpret_cast<uintptr_t>(handle)); };
    CallVk call;
    ffx::DispatchUpscale d{};
    d.header.type = ffx::kDispatchUpscale;
    d.renderSize = {1280, 720};
    d.upscaleSize = {2560, 1440};
    d.motionVectorScale = {-1280.0f, -720.0f};
    d.jitterOffset = {0.25f, -0.5f};
    FsrSetup setup{true, ffx::kDepthInverted, 3840, 2160};
    CHECK(Same(ReadFfxVk(d, setup, call), "no_command_buffer"));
    d.commandList = &commands;
    CHECK(Same(ReadFfxVk(d, setup, call), "no_depth"));
    d.depth.resource = &depth;
    CHECK(Same(ReadFfxVk(d, setup, call), "no_vectors"));
    d.motionVectors.resource = &motion;
    d.depth.description = {2, 28, 1920, 1080, 1, 1, 0, ffx::kUsageDepth};               // R32_FLOAT, a depth target
    d.motionVectors.description = {2, 18, 1920, 1080, 1, 1, 0, 0};                      // R16G16_FLOAT
    d.depth.state = ffx::kStateComputeRead;
    d.motionVectors.state = ffx::kStateComputeRead | ffx::kStatePixelRead;
    d.reset = true;
    CHECK(ReadFfxVk(d, setup, call) == nullptr);
    CHECK(call.runtime == Runtime::eFsr && call.command == &commands && call.flagsKnown && call.inverted && call.reset && !call.displayMotion);
    CHECK(call.depth.image == number(&depth) && !call.depth.view && call.depth.format == vk::kD32 && call.depth.layout == vk::kShaderReadOnly);
    CHECK(call.motion.image == number(&motion) && call.motion.format == vk::kRg16Float && call.motion.layout == vk::kShaderReadOnly);
    CHECK(call.renderWidth == 1280 && call.renderHeight == 720 && call.motionWidth == 1280 && call.motionHeight == 720);
    CHECK(call.outputWidth == 2560 && call.outputHeight == 1440);       // the call's own, not the context's most
    CHECK(call.motionScaleX == -1280.0f && call.motionScaleY == -720.0f && call.jitterX == 0.25f && call.jitterY == -0.5f);
    d.upscaleSize = {};
    CHECK(ReadFfxVk(d, setup, call) == nullptr && call.outputWidth == 3840);
    d.upscaleSize = {2560, 1440};

    // How AMD's back end opens each depth image, and the layouts a shader may read in.
    d.depth.description.usage = ffx::kUsageDepth | ffx::kUsageStencil;
    CHECK(ReadFfxVk(d, setup, call) == nullptr && call.depth.format == vk::kD32S8);
    d.depth.description.format = 8;
    CHECK(ReadFfxVk(d, setup, call) == nullptr && call.depth.format == vk::kD24S8);
    d.depth.description.format = 28;
    d.depth.description.usage = 0;
    CHECK(ReadFfxVk(d, setup, call) == nullptr && call.depth.format == vk::kR32Float);
    d.motionVectors.state = ffx::kStateUnorderedAccess;
    CHECK(ReadFfxVk(d, setup, call) == nullptr && call.motion.layout == vk::kGeneral);
    d.motionVectors.state = 1u << 8;                                                    // a render target still
    CHECK(Same(ReadFfxVk(d, setup, call), "state"));
    d.motionVectors.state = ffx::kStateComputeRead;
    d.motionVectors.description.format = 20;                                            // R16G16_SINT
    CHECK(Same(ReadFfxVk(d, setup, call), "format"));
    d.motionVectors.description.format = 6;

    // Display-size vectors, by the context's flag, or by their size when the context was not seen.
    setup.flags = ffx::kDisplayResolutionMv | ffx::kJitteredMv;
    d.motionVectors.description.width = 2560;
    d.motionVectors.description.height = 1440;
    CHECK(ReadFfxVk(d, setup, call) == nullptr && call.displayMotion && call.jitteredMotion && !call.inverted && call.motionWidth == 2560);
    CHECK(ReadFfxVk(d, FsrSetup{}, call) == nullptr && call.displayMotion && !call.flagsKnown && call.motionHeight == 1440);
    d.motionVectorScale.y = 0.0f;
    CHECK(Same(ReadFfxVk(d, setup, call), "scale"));
    d.motionVectorScale.y = 1.0f;
    d.renderSize.width = 4096;
    CHECK(Same(ReadFfxVk(d, setup, call), "size"));

    // FSR 2: its own states and formats, and the view the game made.
    abi::fsr2::DispatchDescription two{};
    two.commandList = &commands;
    two.renderSize = {1280, 720};
    two.motionVectorScale = {1280.0f, 720.0f};
    two.depth.resource = &depth;
    two.depth.descriptorData = 77;
    two.depth.isDepth = true;
    two.depth.description = {2, 19, 1280, 720, 1, 1, 0};                                 // R32_FLOAT
    two.depth.state = abi::fsr2::kComputeRead;
    two.motionVectors.resource = &motion;
    two.motionVectors.descriptorData = 78;
    two.motionVectors.description = {2, 10, 1280, 720, 1, 1, 0};                         // R16G16_FLOAT
    two.motionVectors.state = abi::fsr2::kUnorderedAccess;
    two.output.description.width = 2560;
    two.output.description.height = 1440;
    CHECK(ReadFsr2Vk(two, FsrSetup{}, call) == nullptr);
    CHECK(call.runtime == Runtime::eFsr2 && call.depth.view == 77 && call.depth.format == vk::kD32 && call.motion.view == 78);
    CHECK(call.motion.format == vk::kRg16Float && call.motion.layout == vk::kGeneral && call.outputWidth == 2560 && !call.displayMotion);
    two.depth.description.format = 0;                                                   // the view says how it is read
    CHECK(ReadFsr2Vk(two, FsrSetup{}, call) == nullptr && call.depth.view == 77);
    two.depth.descriptorData = 0;
    CHECK(Same(ReadFsr2Vk(two, FsrSetup{}, call), "format"));
    two.depth.descriptorData = 77;
    two.depth.state = abi::fsr2::kCopyDest;
    CHECK(Same(ReadFsr2Vk(two, FsrSetup{}, call), "state"));
}
}

int main()
{
    TestRuntimes();
    TestStates();
    TestFormats();
    TestScalesAndSizes();
    TestCameraFromAxes();
    TestCameraFromMatrices();
    TestDeclaredReadings();
    TestTakeover();
    TestAbi();
    TestXessVk();
    TestFsrVk();
    if (gFailures) {
        std::printf("%d check(s) failed\n", gFailures);
        return 1;
    }
    std::printf("game inputs: all checks passed\n");
    return 0;
}
