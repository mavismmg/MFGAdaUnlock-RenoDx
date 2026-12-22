#pragma once
// Game inputs on Vulkan (V1.8.1): one upscaler call of the game's as read, and the reading of XeSS's and FSR's. No Vulkan
// header: handles are numbers here, as they are pointers or 64-bit values in every Vulkan ABI the module runs on.
#include "game_inputs/game_inputs_abi.h"
#include "game_inputs/game_inputs_policy.h"
#include <cstdint>

namespace game_inputs
{
// The VkFormat and VkImageLayout values used here (vulkan_core.h).
namespace vk
{
constexpr int32_t kUnknown = 0, kR16Unorm = 70, kRg16Snorm = 78, kRg16Float = 83, kRgba16Float = 97, kR32Float = 100, kRg32Float = 103,
    kRgba32Float = 109, kD16 = 124, kX8D24 = 125, kD32 = 126, kD16S8 = 128, kD24S8 = 129, kD32S8 = 130;
constexpr int32_t kGeneral = 1, kShaderReadOnly = 5;
}
struct ViewVk
{
    uint64_t view = 0, image = 0;       // VkImageView (0: FSR names none, one is made), VkImage: the game's, valid for the call
    int32_t format = 0;                 // VkFormat
    int32_t layout = vk::kShaderReadOnly;   // VkImageLayout it is in at the call
};
struct CallVk
{
    Runtime runtime = Runtime::eNone;
    void* command = nullptr;            // the game's VkCommandBuffer, open: what is recorded on it runs before the call's work
    ViewVk depth, motion;
    uint32_t renderWidth = 0, renderHeight = 0;     // both read from the origin
    uint32_t motionWidth = 0, motionHeight = 0;
    uint32_t outputWidth = 0, outputHeight = 0;
    float jitterX = 0.0f, jitterY = 0.0f;
    float motionScaleX = 1.0f, motionScaleY = 1.0f; // stored x scale = pixels at motionWidth x motionHeight
    bool displayMotion = false, reset = false, flagsKnown = false, inverted = false, jitteredMotion = false;
};
using CallVkHandler = void (*)(const CallVk& call) noexcept;

// What XeSS was told at its initialisation (known), and its velocity scale.
struct XessSetup
{
    bool known = false;
    uint32_t flags = 0, outputWidth = 0, outputHeight = 0;
    float scaleX = 1.0f, scaleY = 1.0f;
};
// Null: read. Otherwise why the call is not one the feed can use.
inline const char* ReadXessVk(const abi::xess::VkExecuteParams& p, const XessSetup& setup, CallVk& call) noexcept
{
    call = CallVk{};
    // Optional with display-size vectors, and nothing to generate from without it.
    if (!p.depth.view || !p.depth.image) return "no_depth";
    if (!p.velocity.view || !p.velocity.image) return "no_vectors";
    if (p.inputDepthBase.x || p.inputDepthBase.y || p.inputMotionVectorBase.x || p.inputMotionVectorBase.y) return "offset_part";
    call.runtime = Runtime::eXess;
    call.flagsKnown = setup.known;
    call.displayMotion = (setup.flags & abi::xess::kHighResMv) != 0;
    call.outputWidth = setup.outputWidth ? setup.outputWidth : p.output.width;
    call.outputHeight = setup.outputHeight ? setup.outputHeight : p.output.height;
    call.renderWidth = p.inputWidth;
    call.renderHeight = p.inputHeight;
    call.motionWidth = call.displayMotion ? call.outputWidth : p.inputWidth;
    call.motionHeight = call.displayMotion ? call.outputHeight : p.inputHeight;
    if (!FitsTexture(call.renderWidth, call.renderHeight, p.depth.width, p.depth.height)
        || !FitsTexture(call.motionWidth, call.motionHeight, p.velocity.width, p.velocity.height)) return "size";
    XessPixelScale(setup.scaleX, setup.scaleY, (setup.flags & abi::xess::kNdcVelocity) != 0, call.motionWidth, call.motionHeight,
        call.motionScaleX, call.motionScaleY);
    if (!UsableScale(call.motionScaleX, call.motionScaleY)) return "scale";
    call.depth = {p.depth.view, p.depth.image, p.depth.format};
    call.motion = {p.velocity.view, p.velocity.image, p.velocity.format};
    call.jitterX = p.jitterOffsetX;
    call.jitterY = p.jitterOffsetY;
    call.reset = p.resetHistory != 0;
    call.inverted = (setup.flags & abi::xess::kInvertedDepth) != 0;
    call.jitteredMotion = (setup.flags & abi::xess::kJitteredMv) != 0;
    return nullptr;
}

// ---- FSR. AMD's Vulkan back end opens a game's image from the surface format and usage it was described with
// (ffx_vk.cpp getVkFormatFromSurfaceFormatAndUsage); the same view is made here, for the two inputs read.
inline int32_t FfxDepthFormat(uint32_t surface, uint32_t usage) noexcept
{
    const bool depth = (usage & abi::ffx::kUsageDepth) != 0, stencil = (usage & abi::ffx::kUsageStencil) != 0;
    switch (surface) {
    case 28: return depth ? stencil ? vk::kD32S8 : vk::kD32 : vk::kR32Float;     // R32_FLOAT
    case 23: return depth ? stencil ? vk::kD16S8 : vk::kD16 : vk::kR16Unorm;     // R16_UNORM
    case 8: return depth ? stencil ? vk::kD24S8 : vk::kX8D24 : vk::kUnknown;     // R32_UINT
    default: return vk::kUnknown;
    }
}
inline int32_t FfxMotionFormat(uint32_t surface) noexcept
{
    switch (surface) {
    case 3: return vk::kRgba32Float;
    case 4: return vk::kRgba16Float;
    case 6: return vk::kRg32Float;
    case 18: return vk::kRg16Float;
    default: return vk::kUnknown;       // integer vectors cannot be sampled as numbers
    }
}
// FSR 2's own list (ffx_types.h of FSR 2.1 and 2.2).
inline int32_t Fsr2DepthFormat(uint32_t surface, bool depth) noexcept
{
    switch (surface) {
    case 19: return depth ? vk::kD32 : vk::kR32Float;
    case 14: return depth ? vk::kD16 : vk::kR16Unorm;
    case 6: return depth ? vk::kD24S8 : vk::kUnknown;
    default: return vk::kUnknown;
    }
}
inline int32_t Fsr2MotionFormat(uint32_t surface) noexcept
{
    switch (surface) {
    case 2: return vk::kRgba32Float;
    case 3: return vk::kRgba16Float;
    case 5: return vk::kRg32Float;
    case 10: return vk::kRg16Float;
    default: return vk::kUnknown;
    }
}
// The layout of a resource state, where a shader may sample it there. 0: not without a transition, which the call's own
// barriers would not expect.
inline int32_t FfxSampledLayout(uint32_t state) noexcept
{
    namespace ffx = abi::ffx;
    if (state == ffx::kStateCommon || state == ffx::kStateUnorderedAccess || state == (ffx::kStateCopySource | ffx::kStateComputeRead))
        return vk::kGeneral;            // the last one is GENERIC_READ
    if (state && !(state & ~(ffx::kStateComputeRead | ffx::kStatePixelRead))) return vk::kShaderReadOnly;
    return 0;
}
inline int32_t Fsr2SampledLayout(uint32_t state) noexcept
{
    namespace fsr2 = abi::fsr2;
    if (state == fsr2::kComputeRead) return vk::kShaderReadOnly;
    if (state == fsr2::kUnorderedAccess || state == (fsr2::kComputeRead | fsr2::kCopySource)) return vk::kGeneral;
    return 0;
}

// What a context was made with: its creation flags and its output size (0: not said).
struct FsrSetup { bool known = false; uint32_t flags = 0, outputWidth = 0, outputHeight = 0; };

// The sizes, scale and flags both APIs hand over alike. Null: the call is read.
template<typename Description, typename Resource>
const char* ReadFsrCommon(const Description& d, const Resource& output, const FsrSetup& setup, CallVk& call) noexcept
{
    call.flagsKnown = setup.known;
    call.outputWidth = setup.outputWidth ? setup.outputWidth : output.description.width;
    call.outputHeight = setup.outputHeight ? setup.outputHeight : output.description.height;
    call.renderWidth = d.renderSize.width;
    call.renderHeight = d.renderSize.height;
    const auto& motion = d.motionVectors.description;
    call.displayMotion = setup.known ? (setup.flags & abi::ffx::kDisplayResolutionMv) != 0
        : LooksDisplayResolution(motion.width, call.renderWidth, call.outputWidth);
    const Extent extent = MotionExtent(call.displayMotion, call.renderWidth, call.renderHeight, call.outputWidth, call.outputHeight,
        motion.width, motion.height);
    call.motionWidth = extent.width;
    call.motionHeight = extent.height;
    if (!FitsTexture(call.renderWidth, call.renderHeight, d.depth.description.width, d.depth.description.height)
        || !FitsTexture(call.motionWidth, call.motionHeight, motion.width, motion.height)) return "size";
    if (!UsableScale(d.motionVectorScale.x, d.motionVectorScale.y)) return "scale";
    call.motionScaleX = d.motionVectorScale.x;
    call.motionScaleY = d.motionVectorScale.y;
    call.jitterX = d.jitterOffset.x;
    call.jitterY = d.jitterOffset.y;
    call.reset = d.reset;
    call.inverted = (setup.flags & abi::ffx::kDepthInverted) != 0;
    call.jitteredMotion = (setup.flags & abi::ffx::kJitteredMv) != 0;
    return nullptr;
}
// FSR 3.1 and later through the FidelityFX API (amd_fidelityfx_vk.dll).
inline const char* ReadFfxVk(const abi::ffx::DispatchUpscale& d, const FsrSetup& setup, CallVk& call) noexcept
{
    call = CallVk{};
    call.runtime = Runtime::eFsr;
    call.command = d.commandList;
    if (!d.commandList) return "no_command_buffer";
    if (!d.depth.resource) return "no_depth";
    if (!d.motionVectors.resource) return "no_vectors";
    const auto image = [](void* resource) { return uint64_t(reinterpret_cast<uintptr_t>(resource)); };
    call.depth = {0, image(d.depth.resource), FfxDepthFormat(d.depth.description.format, d.depth.description.usage),
        FfxSampledLayout(d.depth.state)};
    call.motion = {0, image(d.motionVectors.resource), FfxMotionFormat(d.motionVectors.description.format),
        FfxSampledLayout(d.motionVectors.state)};
    if (!call.depth.format || !call.motion.format) return "format";
    if (!call.depth.layout || !call.motion.layout) return "state";
    FsrSetup sized = setup;             // the call may upscale to less than the context's most
    if (d.upscaleSize.width && d.upscaleSize.height) { sized.outputWidth = d.upscaleSize.width; sized.outputHeight = d.upscaleSize.height; }
    return ReadFsrCommon(d, d.output, sized, call);
}
// FSR 2.1 and 2.2 as a DLL of their own (ffx_fsr2_api_x64.dll with its Vulkan back end). A resource names its view.
inline const char* ReadFsr2Vk(const abi::fsr2::DispatchDescription& d, const FsrSetup& setup, CallVk& call) noexcept
{
    call = CallVk{};
    call.runtime = Runtime::eFsr2;
    call.command = d.commandList;
    if (!d.commandList) return "no_command_buffer";
    if (!d.depth.resource) return "no_depth";
    if (!d.motionVectors.resource) return "no_vectors";
    const auto image = [](void* resource) { return uint64_t(reinterpret_cast<uintptr_t>(resource)); };
    call.depth = {d.depth.descriptorData, image(d.depth.resource), Fsr2DepthFormat(d.depth.description.format, d.depth.isDepth),
        Fsr2SampledLayout(d.depth.state)};
    call.motion = {d.motionVectors.descriptorData, image(d.motionVectors.resource), Fsr2MotionFormat(d.motionVectors.description.format),
        Fsr2SampledLayout(d.motionVectors.state)};
    // A named view says itself how depth is read; the vectors' format also decides what the copy keeps.
    if ((!call.depth.view && !call.depth.format) || !call.motion.format) return "format";
    if (!call.depth.layout || !call.motion.layout) return "state";
    return ReadFsrCommon(d, d.output, setup, call);
}
}
