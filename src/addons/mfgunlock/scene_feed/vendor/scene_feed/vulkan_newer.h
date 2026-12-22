#pragma once
// What the Vulkan observer reads of Vulkan 1.3 and VK_EXT_multi_draw. The menu and the scene feed are built with the pinned
// Vulkan SDK 1.2.176.1, whose headers end before them, while a game (DXVK 2 among them) draws with both. The values and
// layouts are vulkan_core.h's of SDK 1.4.363.0; a header that has them is left to say so itself.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#ifndef VK_VERSION_1_3
constexpr VkStructureType VK_STRUCTURE_TYPE_RENDERING_INFO = VkStructureType(1000044000);
constexpr VkStructureType VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO = VkStructureType(1000044001);
typedef VkFlags VkRenderingFlags;
constexpr VkRenderingFlags VK_RENDERING_SUSPENDING_BIT = 0x00000002;
constexpr VkRenderingFlags VK_RENDERING_RESUMING_BIT = 0x00000004;
struct VkRenderingAttachmentInfo
{
    VkStructureType sType;
    const void* pNext;
    VkImageView imageView;
    VkImageLayout imageLayout;
    VkResolveModeFlagBits resolveMode;
    VkImageView resolveImageView;
    VkImageLayout resolveImageLayout;
    VkAttachmentLoadOp loadOp;
    VkAttachmentStoreOp storeOp;
    VkClearValue clearValue;
};
struct VkRenderingInfo
{
    VkStructureType sType;
    const void* pNext;
    VkRenderingFlags flags;
    VkRect2D renderArea;
    uint32_t layerCount;
    uint32_t viewMask;
    uint32_t colorAttachmentCount;
    const VkRenderingAttachmentInfo* pColorAttachments;
    const VkRenderingAttachmentInfo* pDepthAttachment;
    const VkRenderingAttachmentInfo* pStencilAttachment;
};
struct VkDeviceImageMemoryRequirements
{
    VkStructureType sType;
    const void* pNext;
    const VkImageCreateInfo* pCreateInfo;
    VkImageAspectFlagBits planeAspect;
};
static_assert(sizeof(VkRenderingAttachmentInfo) == 72 && sizeof(VkRenderingInfo) == 72 && sizeof(VkDeviceImageMemoryRequirements) == 32,
    "64-bit layouts of vulkan_core.h");
typedef void (VKAPI_PTR* PFN_vkCmdBeginRendering)(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo);
typedef void (VKAPI_PTR* PFN_vkCmdEndRendering)(VkCommandBuffer commandBuffer);
typedef void (VKAPI_PTR* PFN_vkGetDeviceImageMemoryRequirements)(VkDevice device, const VkDeviceImageMemoryRequirements* pInfo,
    VkMemoryRequirements2* pMemoryRequirements);
#endif

#ifndef VK_EXT_multi_draw
struct VkMultiDrawInfoEXT { uint32_t firstVertex, vertexCount; };
struct VkMultiDrawIndexedInfoEXT { uint32_t firstIndex, indexCount; int32_t vertexOffset; };
typedef void (VKAPI_PTR* PFN_vkCmdDrawMultiEXT)(VkCommandBuffer commandBuffer, uint32_t drawCount, const VkMultiDrawInfoEXT* pVertexInfo,
    uint32_t instanceCount, uint32_t firstInstance, uint32_t stride);
typedef void (VKAPI_PTR* PFN_vkCmdDrawMultiIndexedEXT)(VkCommandBuffer commandBuffer, uint32_t drawCount, const VkMultiDrawIndexedInfoEXT* pIndexInfo,
    uint32_t instanceCount, uint32_t firstInstance, uint32_t stride, const int32_t* pVertexOffset);
#endif
