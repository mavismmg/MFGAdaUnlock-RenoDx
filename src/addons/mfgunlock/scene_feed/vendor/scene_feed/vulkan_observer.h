#pragma once
// SceneFeed live: the Vulkan observer (V1.8.1). For a Vulkan game that hands its depth and vectors to no upscaler, and for
// DirectX 8 and 9 games on DXVK: it finds the scene's depth buffer, and a vector target where the game draws one, from
// what the game records, and has them copied for the front (vulkan_input_ring.h RecordFound).
//
// It counts the draws of every pass by the depth image they went to. At each present the busiest scene-sized one is the
// scene's (live_policy::DepthPicker, the rule of the DirectX observers), and vulkan_observer_policy.h says after which of
// its passes to copy it. Nothing of the game's is changed but this: its depth and vector images may be copied from
// (TRANSFER_SRC), and what a pass draws into its depth is kept (storeOp STORE).
//
// The wrappers of overlay_vulkan.cpp call in here. Everything but the draw count takes a lock; a draw only adds to a
// record of its command buffer, which the game records from one thread at a time.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <Windows.h>
#include <vulkan/vulkan.h>
#include "scene_feed/vulkan_newer.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace scene_feed::vulkan_observer
{
// The device whose images are followed, from its creation to its end. One at a time: the game's renderer.
void Open(VkDevice device) noexcept;
void Close(VkDevice device) noexcept;
bool Follows(VkDevice device) noexcept;

namespace detail { extern std::atomic<bool> counting; }
// Passes and draws matter now: a chain of the front's is presented and no upscaler call feeds it.
inline bool Counting() noexcept { return detail::counting.load(std::memory_order_relaxed); }

// ---- objects. EditImage: the create info with the use the copy needs, or `info` itself.
const VkImageCreateInfo* EditImage(VkDevice device, const VkImageCreateInfo* info, VkImageCreateInfo& storage) noexcept;
void ImageCreated(VkDevice device, const VkImageCreateInfo& info, VkImage image) noexcept;
void ImageDestroyed(VkImage image) noexcept;
void ViewCreated(const VkImageViewCreateInfo& info, VkImageView view) noexcept;
void ViewDestroyed(VkImageView view) noexcept;
// The attachments with depth kept, or `info` itself. `storage` lives for the call.
const VkRenderPassCreateInfo* EditPass(VkDevice device, const VkRenderPassCreateInfo* info, VkRenderPassCreateInfo& edited,
    std::vector<VkAttachmentDescription>& storage) noexcept;
const VkRenderPassCreateInfo2* EditPass(VkDevice device, const VkRenderPassCreateInfo2* info, VkRenderPassCreateInfo2& edited,
    std::vector<VkAttachmentDescription2>& storage) noexcept;
void PassCreated(VkDevice device, const VkRenderPassCreateInfo& info, VkRenderPass pass) noexcept;
void PassCreated(VkDevice device, const VkRenderPassCreateInfo2& info, VkRenderPass pass) noexcept;
void PassDestroyed(VkRenderPass pass) noexcept;
void FramebufferCreated(VkDevice device, const VkFramebufferCreateInfo& info, VkFramebuffer framebuffer) noexcept;
void FramebufferDestroyed(VkFramebuffer framebuffer) noexcept;

// ---- recording. `Ended` follows the game's own end of the pass, where copies may be recorded.
void Begun(VkCommandBuffer command) noexcept;
void PassBegins(VkCommandBuffer command, const VkRenderPassBeginInfo& info) noexcept;
const VkRenderingInfo* EditRendering(const VkRenderingInfo* info, VkRenderingInfo& edited, VkRenderingAttachmentInfo& depth) noexcept;
void RenderingBegins(VkCommandBuffer command, const VkRenderingInfo& info) noexcept;
void Drawn(VkCommandBuffer command, uint32_t draws) noexcept;
void ClearedInside(VkCommandBuffer command, uint32_t count, const VkClearAttachment* attachments) noexcept;
void ClearedDepth(VkImage image, float value) noexcept;
void Executed(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept;
void Ended(VkCommandBuffer command) noexcept;

// ---- the present. `fed`: an upscaler call of the game's gave this frame its inputs.
void Present(uint32_t width, uint32_t height, bool fed) noexcept;
// The feed proved a vector target's reading, or found it holds no vectors: another one gets its turn.
void MotionJudged(uint64_t key, bool accepted) noexcept;
void Describe(char* text, size_t count) noexcept;
}
