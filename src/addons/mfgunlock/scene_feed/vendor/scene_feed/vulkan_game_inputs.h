#pragma once
// SceneFeed live: what a Vulkan game hands its own upscaler, for the generator behind the Vulkan front (V1.8.1). The
// game's upscaler runs as it always does. DirectX games' calls are game_inputs/game_inputs.h's.
struct NVSDK_NGX_Parameter;
namespace game_inputs { struct CallVk; }

namespace scene_feed::vulkan_inputs
{
// The game's DLSS Super Resolution or Ray Reconstruction evaluation on `command` (a VkCommandBuffer), before it runs.
void OnDlssEvaluate(void* command, const NVSDK_NGX_Parameter* parameters) noexcept;
// Its XeSS or FSR call, before it runs (game_inputs::SetFeedHandlerVk).
void OnCall(const game_inputs::CallVk& call) noexcept;
}
