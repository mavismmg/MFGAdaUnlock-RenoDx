#pragma once
// SceneFeed live, the Vulkan front (vulkan_front.h): the game's device as its parts share it. Not for other modules.
#include "scene_feed/vulkan_front.h"
#include <mutex>
#include <memory>
#include <unordered_map>
#include <vector>

namespace scene_feed::vulkan_front
{
#define MFG_VK_FRONT_FUNCTIONS(X) \
    X(GetDeviceQueue) X(QueueSubmit) X(QueueWaitIdle) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) \
    X(AllocateMemory) X(FreeMemory) X(BindImageMemory) X(CreateSemaphore) X(DestroySemaphore) \
    X(GetMemoryWin32HandlePropertiesKHR) X(ImportSemaphoreWin32HandleKHR)
// For the copies of the game's upscaler inputs (vulkan_input_ring.h). A device without them still gets its chain.
#define MFG_VK_INPUT_FUNCTIONS(X) \
    X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) X(DestroyShaderModule) \
    X(CreateComputePipelines) X(DestroyPipeline) X(CmdPipelineBarrier) X(CmdBindPipeline) X(CmdPushConstants) X(CmdDispatch) \
    X(CmdPushDescriptorSetKHR)
// For what the observer finds (vulkan_observer.h): plain copies on the game's command buffer, converted on one of ours.
#define MFG_VK_OBSERVER_FUNCTIONS(X) \
    X(CmdCopyImage) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer)

class InputRing;
struct DeviceState
{
    VkDevice handle = VK_NULL_HANDLE;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    LUID luid{};
    // The queue PrepareDevice added. Only the front submits to it, under this lock.
    std::mutex queueMutex;
    VkQueue queue = VK_NULL_HANDLE;
    bool inputs = false;            // everything the input copies need is there
    bool observes = false;          // and what the observer needs
    VkPhysicalDeviceMemoryProperties memory{};
    std::vector<uint32_t> families; // of the queues the device was made with
    std::mutex queuesMutex;
    std::unordered_map<VkQueue, uint32_t> queues;   // the game's, with their families
    // Every ring made on this device. The game's command buffers may name a ring's objects until the device goes.
    std::vector<std::shared_ptr<InputRing>> rings;
#define MFG_VK_FIELD(name) PFN_vk##name name = nullptr;
    MFG_VK_FRONT_FUNCTIONS(MFG_VK_FIELD)
    MFG_VK_INPUT_FUNCTIONS(MFG_VK_FIELD)
    MFG_VK_OBSERVER_FUNCTIONS(MFG_VK_FIELD)
#undef MFG_VK_FIELD
};

// Whether the device can open a DirectX 12 texture as this image, and opening one: `handle` stays the caller's. After a
// failure what was made is still the caller's to destroy.
bool Importable(const DeviceState& device, const VkImageCreateInfo& image) noexcept;
VkResult OpenShared(const DeviceState& device, const VkImageCreateInfo& info, HANDLE handle, VkImage& image, VkDeviceMemory& memory) noexcept;
}
