// SceneFeed live: a Vulkan game's upscaler calls as the generator's inputs (vulkan_game_inputs.h).
#include "scene_feed/vulkan_game_inputs.h"
#include "game_inputs/game_inputs_vk.h"
#include "scene_feed/live.h"
#include "scene_feed/vulkan_front.h"
#include "xess/vulkan/dlss_vk_parameters.h"

namespace scene_feed::vulkan_inputs
{
void OnDlssEvaluate(void* command, const NVSDK_NGX_Parameter* parameters) noexcept
{
    if (!command || !parameters || !vulkan_front::TakesInputs() || !live::GameInputsWanted()) return;
    try {
        xess_vulkan::DlssInputs inputs;
        if (!xess_vulkan::ReadDlssParameters(parameters, inputs)
            || !game_inputs::UsableScale(inputs.motionScaleX, inputs.motionScaleY)) return;
        vulkan_front::RecordInputs(static_cast<VkCommandBuffer>(command), inputs, uint32_t(game_inputs::Runtime::eDlss));
    } catch (...) {}
}

void OnCall(const game_inputs::CallVk& call) noexcept
{
    if (!call.command || !vulkan_front::TakesInputs() || !live::GameInputsWanted()) return;
    xess_vulkan::DlssInputs inputs;     // the ring's form of any upscaler's inputs
    inputs.depth = reinterpret_cast<VkImage>(call.depth.image);
    inputs.depthView = reinterpret_cast<VkImageView>(call.depth.view);
    inputs.depthFormat = VkFormat(call.depth.format);
    inputs.depthLayout = VkImageLayout(call.depth.layout);
    inputs.motion = reinterpret_cast<VkImage>(call.motion.image);
    inputs.motionView = reinterpret_cast<VkImageView>(call.motion.view);
    inputs.motionFormat = VkFormat(call.motion.format);
    inputs.motionLayout = VkImageLayout(call.motion.layout);
    inputs.renderWidth = call.renderWidth;
    inputs.renderHeight = call.renderHeight;
    inputs.motionWidth = call.motionWidth;
    inputs.motionHeight = call.motionHeight;
    inputs.outputWidth = call.outputWidth;
    inputs.outputHeight = call.outputHeight;
    inputs.jitterX = call.jitterX;
    inputs.jitterY = call.jitterY;
    inputs.motionScaleX = call.motionScaleX;
    inputs.motionScaleY = call.motionScaleY;
    inputs.reset = call.reset;
    inputs.flagsKnown = call.flagsKnown;
    inputs.depthInverted = call.inverted;
    inputs.motionJittered = call.jitteredMotion;
    inputs.motionLowRes = !call.displayMotion;
    vulkan_front::RecordInputs(static_cast<VkCommandBuffer>(call.command), inputs, uint32_t(call.runtime));
}
}
