// SPDX-License-Identifier: MIT
#pragma once
// 32-bit games: what feed_vulkan.cpp asks of the feed (scene_feed/live.h in a 64-bit one).
#include "scene_feed/live_policy.h"
#include "scene_feed/vulkan_front.h"

namespace scene_feed::live
{
const live_policy::Settings& Config() noexcept;
bool VulkanPrepared() noexcept;
bool CreateVulkan(const vulkan_front::Request& request, VkSwapchainKHR* chain) noexcept;
inline void BeforeNgxD3D11Init() noexcept {}
}
namespace scene_feed::game32
{
// The game's device was made: the helper starts, for the same adapter.
void DeviceMade(PFN_vkGetInstanceProcAddr gipa, VkInstance instance, VkPhysicalDevice physical) noexcept;
// After a present of a chain of the driver's own: true once the game has to make it again, now that the helper is ready.
bool TakeOver(VkSwapchainKHR chain) noexcept;
}
