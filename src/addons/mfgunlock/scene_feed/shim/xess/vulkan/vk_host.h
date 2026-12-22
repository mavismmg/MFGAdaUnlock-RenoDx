// SPDX-License-Identifier: MIT
#pragma once
// The one structure the scene feed takes from MFG-Unlocker's Vulkan host (vk_host.h, 1.8.1).
#include <vulkan/vulkan.h>
#include <cstdint>
namespace xess_vulkan
{
struct DlssInputs
{
    VkImage depth = VK_NULL_HANDLE;
    VkImageView depthView = VK_NULL_HANDLE;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    VkImage motion = VK_NULL_HANDLE;
    VkImageView motionView = VK_NULL_HANDLE;
    VkFormat motionFormat = VK_FORMAT_UNDEFINED;
    uint32_t renderWidth = 0, renderHeight = 0;   // the rendered area
    uint32_t motionWidth = 0, motionHeight = 0;   // the motion vectors' area in the game's image (render or output size)
    uint32_t outputWidth = 0, outputHeight = 0;
    float jitterX = 0, jitterY = 0;
    float motionScaleX = 1, motionScaleY = 1;
    bool reset = false;
    bool depthInverted = false;
    bool motionJittered = false;
    bool motionLowRes = true;
    bool flagsKnown = false;   // the create flags came from the feature's own parameters
    // The layouts the views are sampled in (SHADER_READ_ONLY_OPTIMAL for DLSS's own inputs).
    VkImageLayout depthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageLayout motionLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // Camera and frame time when the provider knows them (OptiScaler); 0 = a generic projection, measured time.
    float cameraNear = 0, cameraFar = 0, cameraVFov = 0;
    float frameTimeMs = 0;
};
}
