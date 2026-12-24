// SPDX-License-Identifier: MIT
// 2.0.0: the Vulkan entry points of a game the scene feed serves (feed_host.hpp): a Vulkan game without DLSS, or a
// DirectX 8 or 9 game on DXVK. The tags are overlay_vulkan.cpp's of MFG-Unlocker 1.8.1 (dashdogy, MIT; PROVENANCE.md);
// how they are placed is MFG Unlock's: on vulkan-1's exports from ReShade's create_device event, as native_vulkan.cpp
// does for the other Vulkan routes. One route has the process: with this one, none of native_vulkan.cpp's hooks go in.
//
// An exported function always goes on through the loader's own dispatch, so a second device or GPU gets its driver's.
#include "feed_host.hpp"

#ifdef _WIN64
#include "game_inputs/game_inputs.h"
#include "scene_feed/live.h"
#else
#include "game32/live32.h"
#endif
#include "overlay_graphics_api.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "scene_feed/vulkan_front.h"
#include "scene_feed/vulkan_observer.h"
#include "single_module.h"

#include <MinHook.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
namespace front = scene_feed::vulkan_front;
namespace live = scene_feed::live;

bool Inside() noexcept { return single_overlay::gInsideOverlay; }

// The front's own calls come from this module.
bool FromSelf(const void* caller) noexcept {
  static const auto range = [] {
    const auto base = reinterpret_cast<uintptr_t>(single_module::Self());
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return std::pair<uintptr_t, uintptr_t>(base, base + nt->OptionalHeader.SizeOfImage);
  }();
  const auto at = reinterpret_cast<uintptr_t>(caller);
  return at >= range.first && at < range.second;
}

std::atomic<VkInstance> g_instance{VK_NULL_HANDLE};
std::atomic<uint32_t> g_version{VK_API_VERSION_1_0};
std::atomic<bool> g_active{false};
PFN_vkGetInstanceProcAddr g_gipa = nullptr;  // the loader's, beneath the hook

std::mutex g_lock;
std::unordered_map<VkSurfaceKHR, HWND> g_surfaces;
std::unordered_map<VkSwapchainKHR, HWND> g_native;  // the driver's chains, by window

template <int Slot, class Tag, class Result, class... Args>
struct Hooked {
  static inline std::atomic<void*> real{nullptr};
  static __declspec(noinline) Result VKAPI_CALL Call(Args... args) {
    const auto original = reinterpret_cast<Result(VKAPI_PTR*)(Args...)>(real.load(std::memory_order_acquire));
    if (FromSelf(_ReturnAddress())) return original(args...);
    return Tag::Call(original, args...);
  }
};
struct Entry {
  const char* name;
  void* hook;
  std::atomic<void*>* real;
  bool exported;
};
template <int Slot, class Tag, class Result, class... Args>
void Add(std::vector<Entry>& entries, const char* name, bool wanted) {
  using Hook = Hooked<Slot, Tag, Result, Args...>;
  if (wanted) entries.push_back({name, reinterpret_cast<void*>(&Hook::Call), &Hook::real, false});
}
std::vector<Entry>& Entries() {
  static std::vector<Entry> entries;
  return entries;
}

// What a resolver answers. A function vulkan-1 does not export goes on to what was resolved first; another device's own
// (a second driver) stays as it is.
PFN_vkVoidFunction Wrap(const char* name, PFN_vkVoidFunction original) noexcept {
  if (name == nullptr || original == nullptr) return original;
  for (const Entry& entry : Entries()) {
    if (std::strcmp(entry.name, name) != 0) continue;
    if (!entry.exported) {
      void* none = nullptr;
      if (!entry.real->compare_exchange_strong(none, reinterpret_cast<void*>(original)) && none != reinterpret_cast<void*>(original) &&
          reinterpret_cast<void*>(original) != entry.hook)
        return original;
    }
    return reinterpret_cast<PFN_vkVoidFunction>(entry.hook);
  }
  return original;
}

struct GipaTag {
  static PFN_vkVoidFunction Call(PFN_vkGetInstanceProcAddr original, VkInstance instance, const char* name) {
    if (instance != VK_NULL_HANDLE) g_instance.store(instance);
    return Wrap(name, original(instance, name));
  }
};
struct GdpaTag {
  static PFN_vkVoidFunction Call(PFN_vkGetDeviceProcAddr original, VkDevice device, const char* name) {
    return Wrap(name, original(device, name));
  }
};
struct EnumeratePhysicalTag {
  static VkResult Call(PFN_vkEnumeratePhysicalDevices original, VkInstance instance, uint32_t* count, VkPhysicalDevice* devices) {
    g_instance.store(instance);
    return original(instance, count, devices);
  }
};
// What the game is told a device has, without the extensions a chain of the feed's does not answer (HiddenExtension).
struct EnumerateDeviceExtensionsTag
{
    static VkResult Call(PFN_vkEnumerateDeviceExtensionProperties original, VkPhysicalDevice physical, const char* layer,
        uint32_t* count, VkExtensionProperties* properties)
    {
        if (Inside() || layer || !count || !scene_feed::live::VulkanPrepared()) return original(physical, layer, count, properties);
        try
        {
            uint32_t offered = 0;
            VkResult result = original(physical, layer, &offered, nullptr);
            if (result != VK_SUCCESS) return result;
            std::vector<VkExtensionProperties> list(offered);
            result = original(physical, layer, &offered, list.data());
            if (result != VK_SUCCESS && result != VK_INCOMPLETE) return result;
            list.resize(offered);
            std::erase_if(list, [](const VkExtensionProperties& entry) {
                return scene_feed::vulkan_front::HiddenExtension(entry.extensionName); });
            const uint32_t shown = static_cast<uint32_t>(list.size());
            if (!properties) { *count = shown; return VK_SUCCESS; }
            const uint32_t given = (std::min)(*count, shown);
            std::copy_n(list.begin(), given, properties);
            *count = given;
            return given < shown ? VK_INCOMPLETE : VK_SUCCESS;
        }
        catch (...) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
    }
};
struct CreateDeviceTag {
  static VkResult Call(PFN_vkCreateDevice original, VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
                       const VkAllocationCallbacks* allocator, VkDevice* output) {
    if (Inside() || info == nullptr || output == nullptr) return original(physical, info, allocator, output);
    auto edit = front::PrepareDevice(g_instance.load(), g_version.load(), g_gipa, physical, info);
    VkResult result = original(physical, front::EditedInfo(edit.get(), info), allocator, output);
    if (result != VK_SUCCESS && edit) {
      single_module::Log((L"SceneFeed: the driver refused the edited Vulkan device (" + std::to_wstring(int(result)) +
                          L"); creating it as the game asked").c_str());
      front::DeviceCreationFailed(edit.get());
      edit.reset();
      result = original(physical, info, allocator, output);
    }
    if (result == VK_SUCCESS && edit) {
      front::DeviceCreated(std::move(edit), *output);
      if (live::Config().observeVulkan && front::CanObserve(*output)) scene_feed::vulkan_observer::Open(*output);
      live::BeforeNgxD3D11Init();
#ifndef _WIN64
      scene_feed::game32::DeviceMade(g_gipa, g_instance.load(), physical);
#endif
    }
    return result;
  }
};
struct DestroyDeviceTag {
  static void Call(PFN_vkDestroyDevice original, VkDevice device, const VkAllocationCallbacks* allocator) {
    if (!Inside()) front::DeviceDestroying(device);
    original(device, allocator);
  }
};
struct GetQueueTag {
  static void Call(PFN_vkGetDeviceQueue original, VkDevice device, uint32_t family, uint32_t index, VkQueue* output) {
    original(device, family, index, output);
    if (!Inside() && output != nullptr && *output != VK_NULL_HANDLE) front::QueueSeen(device, family, *output);
  }
};
struct GetQueue2Tag {
  static void Call(PFN_vkGetDeviceQueue2 original, VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* output) {
    original(device, info, output);
    if (!Inside() && info != nullptr && output != nullptr && *output != VK_NULL_HANDLE)
      front::QueueSeen(device, info->queueFamilyIndex, *output);
  }
};
struct CreateSurfaceTag {
  static VkResult Call(PFN_vkCreateWin32SurfaceKHR original, VkInstance instance, const VkWin32SurfaceCreateInfoKHR* info,
                       const VkAllocationCallbacks* allocator, VkSurfaceKHR* output) {
    const VkResult result = original(instance, info, allocator, output);
    if (!Inside() && result == VK_SUCCESS && info != nullptr && output != nullptr) {
      g_instance.store(instance);
      std::lock_guard lock(g_lock);
      g_surfaces[*output] = info->hwnd;
    }
    return result;
  }
};
struct DestroySurfaceTag {
  static void Call(PFN_vkDestroySurfaceKHR original, VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* allocator) {
    HWND window = nullptr;
    if (!Inside()) {
      std::lock_guard lock(g_lock);
      if (const auto found = g_surfaces.find(surface); found != g_surfaces.end()) {
        window = found->second;
        g_surfaces.erase(found);
      }
    }
    if (window != nullptr) front::SurfaceDestroyed(window);
    original(instance, surface, allocator);
  }
};
struct CreateSwapchainTag {
  static VkResult Call(PFN_vkCreateSwapchainKHR original, VkDevice device, const VkSwapchainCreateInfoKHR* info,
                       const VkAllocationCallbacks* allocator, VkSwapchainKHR* output) {
    if (Inside() || info == nullptr || output == nullptr) return original(device, info, allocator, output);
    VkSwapchainCreateInfoKHR used = *info;
    front::Request request;
    request.device = device;
    request.info = info;
    {
      std::lock_guard lock(g_lock);
      if (const auto found = g_surfaces.find(info->surface); found != g_surfaces.end()) request.window = found->second;
      for (const auto& [chain, window] : g_native)
        if (request.window != nullptr && window == request.window) request.nativeOnWindow = true;
    }
    if (const auto prepare = mfgunlock::scenefeed::callbacks().before_vulkan_chain) prepare();
    if (live::CreateVulkan(request, output)) return VK_SUCCESS;
    // Declined: the window is free of ours before the driver's chain is made, and a handle of ours stays here.
    if (request.window != nullptr && front::GiveBack(request.window, info->oldSwapchain)) used.oldSwapchain = VK_NULL_HANDLE;
    const VkResult result = original(device, &used, allocator, output);
    if (result == VK_SUCCESS) {
      std::lock_guard lock(g_lock);
      g_native[*output] = request.window;
    }
    return result;
  }
};
struct DestroySwapchainTag {
  static void Call(PFN_vkDestroySwapchainKHR original, VkDevice device, VkSwapchainKHR chain, const VkAllocationCallbacks* allocator) {
    if (!Inside() && front::Destroy(device, chain)) return;
    {
      std::lock_guard lock(g_lock);
      g_native.erase(chain);
    }
    original(device, chain, allocator);
  }
};
struct GetImagesTag {
  static VkResult Call(PFN_vkGetSwapchainImagesKHR original, VkDevice device, VkSwapchainKHR chain, uint32_t* count, VkImage* images) {
    VkResult result = VK_SUCCESS;
    if (!Inside() && front::GetImages(chain, count, images, result)) return result;
    return original(device, chain, count, images);
  }
};
struct AcquireTag {
  static VkResult Call(PFN_vkAcquireNextImageKHR original, VkDevice device, VkSwapchainKHR chain, uint64_t timeout,
                       VkSemaphore semaphore, VkFence fence, uint32_t* index) {
    VkResult result = VK_SUCCESS;
    if (!Inside() && front::Acquire(chain, timeout, semaphore, fence, index, result)) return result;
    return original(device, chain, timeout, semaphore, fence, index);
  }
};
struct Acquire2Tag {
  static VkResult Call(PFN_vkAcquireNextImage2KHR original, VkDevice device, const VkAcquireNextImageInfoKHR* info, uint32_t* index) {
    VkResult result = VK_SUCCESS;
    if (!Inside() && info != nullptr &&
        front::Acquire(info->swapchain, info->timeout, info->semaphore, info->fence, index, result))
      return result;
    return original(device, info, index);
  }
};
struct PresentTag {
  static VkResult Call(PFN_vkQueuePresentKHR original, VkQueue queue, const VkPresentInfoKHR* info) {
    VkResult result = VK_SUCCESS;
    if (!Inside() && info != nullptr && info->swapchainCount != 0 && info->pSwapchains != nullptr && info->pImageIndices != nullptr &&
        front::Present(queue, info, result))
      return result;
#ifdef _WIN64
    return original(queue, info);
#else
    // The helper takes seconds to start: the game shows its own frames meanwhile, and makes its chain again after.
    result = original(queue, info);
    if (result == VK_SUCCESS && !Inside() && info != nullptr && info->swapchainCount == 1 && info->pSwapchains != nullptr &&
        scene_feed::game32::TakeOver(info->pSwapchains[0])) {
      if (info->pResults != nullptr) info->pResults[0] = VK_ERROR_OUT_OF_DATE_KHR;
      return VK_ERROR_OUT_OF_DATE_KHR;
    }
    return result;
#endif
  }
};
struct DeviceWaitIdleTag {
  static VkResult Call(PFN_vkDeviceWaitIdle original, VkDevice device) {
    const auto held = Inside() ? front::QueueHold{} : front::HoldQueue(device);
    return original(device);
  }
};
struct SetHdrMetadataTag {
  static void Call(PFN_vkSetHdrMetadataEXT original, VkDevice device, uint32_t count, const VkSwapchainKHR* chains,
                   const VkHdrMetadataEXT* metadata) {
    if (Inside() || chains == nullptr || metadata == nullptr) {
      original(device, count, chains, metadata);
      return;
    }
    for (uint32_t i = 0; i < count; ++i)
      if (!front::SetHdrMetadata(chains[i], metadata[i])) original(device, 1, &chains[i], &metadata[i]);
  }
};

// V1.8.1: which submission carries a copy of the game's upscaler inputs, and which one a present waits for
// (scene_feed/vulkan_input_ring.h). One atomic load a call until an input was copied.
struct QueueSubmitTag
{
    static VkResult Call(PFN_vkQueueSubmit original, VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
    {
        if (!Inside() && submits && scene_feed::vulkan_front::WatchesSubmits())
            for (uint32_t index = 0; index < count; ++index)
                scene_feed::vulkan_front::Submitting(queue, submits[index].pCommandBuffers, submits[index].commandBufferCount,
                    submits[index].pSignalSemaphores, submits[index].signalSemaphoreCount);
        return original(queue, count, submits, fence);
    }
};
struct QueueSubmit2Tag
{
    static VkResult Call(PFN_vkQueueSubmit2KHR original, VkQueue queue, uint32_t count, const VkSubmitInfo2KHR* submits, VkFence fence)
    {
        if (!Inside() && submits && scene_feed::vulkan_front::WatchesSubmits())
            try
            {
                std::vector<VkCommandBuffer> commands;
                std::vector<VkSemaphore> signals;
                for (uint32_t index = 0; index < count; ++index)
                {
                    commands.clear();
                    signals.clear();
                    for (uint32_t at = 0; at < submits[index].commandBufferInfoCount; ++at)
                        commands.push_back(submits[index].pCommandBufferInfos[at].commandBuffer);
                    for (uint32_t at = 0; at < submits[index].signalSemaphoreInfoCount; ++at)
                        signals.push_back(submits[index].pSignalSemaphoreInfos[at].semaphore);
                    scene_feed::vulkan_front::Submitting(queue, commands.data(), static_cast<uint32_t>(commands.size()),
                        signals.data(), static_cast<uint32_t>(signals.size()));
                }
            }
            catch (...) {}
        return original(queue, count, submits, fence);
    }
};
// V1.8.1: the scene feed's observer (scene_feed/vulkan_observer.h). Installed only where its feed may take the game
// (Wrap), and passed straight on for anything but the device it follows.
namespace observer = scene_feed::vulkan_observer;
struct ObservedCreateImageTag
{
    static VkResult Call(PFN_vkCreateImage original, VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image)
    {
        if (Inside() || !info || !image) return original(device, info, allocator, image);
        VkImageCreateInfo storage;
        const VkImageCreateInfo* used = observer::EditImage(device, info, storage);
        VkResult result = original(device, used, allocator, image);
        if (result != VK_SUCCESS && used != info) result = original(device, used = info, allocator, image);
        if (result == VK_SUCCESS) observer::ImageCreated(device, *used, *image);
        return result;
    }
};
struct ObservedImageRequirementsTag    // asked of an image not made yet: as it will be made
{
    static void Call(PFN_vkGetDeviceImageMemoryRequirements original, VkDevice device, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* needs)
    {
        if (Inside() || !info || !info->pCreateInfo) { original(device, info, needs); return; }
        VkImageCreateInfo storage;
        VkDeviceImageMemoryRequirements edited = *info;
        edited.pCreateInfo = observer::EditImage(device, info->pCreateInfo, storage);
        original(device, &edited, needs);
    }
};
struct ObservedDestroyImageTag
{
    static void Call(PFN_vkDestroyImage original, VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
    {
        if (!Inside()) observer::ImageDestroyed(image);
        original(device, image, allocator);
    }
};
struct ObservedCreateViewTag
{
    static VkResult Call(PFN_vkCreateImageView original, VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
    {
        const VkResult result = original(device, info, allocator, view);
        if (!Inside() && result == VK_SUCCESS && info && view && observer::Follows(device)) observer::ViewCreated(*info, *view);
        return result;
    }
};
struct ObservedDestroyViewTag
{
    static void Call(PFN_vkDestroyImageView original, VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator)
    {
        if (!Inside() && observer::Follows(device)) observer::ViewDestroyed(view);
        original(device, view, allocator);
    }
};
struct ObservedCreatePassTag
{
    static VkResult Call(PFN_vkCreateRenderPass original, VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* pass)
    {
        if (Inside() || !info || !pass || !observer::Follows(device)) return original(device, info, allocator, pass);
        VkRenderPassCreateInfo edited;
        std::vector<VkAttachmentDescription> storage;
        const VkResult result = original(device, observer::EditPass(device, info, edited, storage), allocator, pass);
        if (result == VK_SUCCESS) observer::PassCreated(device, *info, *pass);
        return result;
    }
};
struct ObservedCreatePass2Tag
{
    static VkResult Call(PFN_vkCreateRenderPass2 original, VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* allocator, VkRenderPass* pass)
    {
        if (Inside() || !info || !pass || !observer::Follows(device)) return original(device, info, allocator, pass);
        VkRenderPassCreateInfo2 edited;
        std::vector<VkAttachmentDescription2> storage;
        const VkResult result = original(device, observer::EditPass(device, info, edited, storage), allocator, pass);
        if (result == VK_SUCCESS) observer::PassCreated(device, *info, *pass);
        return result;
    }
};
struct ObservedDestroyPassTag
{
    static void Call(PFN_vkDestroyRenderPass original, VkDevice device, VkRenderPass pass, const VkAllocationCallbacks* allocator)
    {
        if (!Inside() && observer::Follows(device)) observer::PassDestroyed(pass);
        original(device, pass, allocator);
    }
};
struct ObservedCreateFramebufferTag
{
    static VkResult Call(PFN_vkCreateFramebuffer original, VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
    {
        const VkResult result = original(device, info, allocator, framebuffer);
        if (!Inside() && result == VK_SUCCESS && info && framebuffer) observer::FramebufferCreated(device, *info, *framebuffer);
        return result;
    }
};
struct ObservedDestroyFramebufferTag
{
    static void Call(PFN_vkDestroyFramebuffer original, VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* allocator)
    {
        if (!Inside() && observer::Follows(device)) observer::FramebufferDestroyed(framebuffer);
        original(device, framebuffer, allocator);
    }
};
struct ObservedBeginTag
{
    static VkResult Call(PFN_vkBeginCommandBuffer original, VkCommandBuffer command, const VkCommandBufferBeginInfo* info)
    {
        const VkResult result = original(command, info);
        if (!Inside() && result == VK_SUCCESS && observer::Counting()) observer::Begun(command);
        return result;
    }
};
struct ObservedBeginPassTag
{
    static void Call(PFN_vkCmdBeginRenderPass original, VkCommandBuffer command, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
    {
        if (!Inside() && info && observer::Counting()) observer::PassBegins(command, *info);
        original(command, info, contents);
    }
};
struct ObservedBeginPass2Tag
{
    static void Call(PFN_vkCmdBeginRenderPass2 original, VkCommandBuffer command, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo* subpass)
    {
        if (!Inside() && info && observer::Counting()) observer::PassBegins(command, *info);
        original(command, info, subpass);
    }
};
struct ObservedEndPassTag
{
    static void Call(PFN_vkCmdEndRenderPass original, VkCommandBuffer command)
    {
        original(command);
        if (!Inside() && observer::Counting()) observer::Ended(command);
    }
};
struct ObservedEndPass2Tag
{
    static void Call(PFN_vkCmdEndRenderPass2 original, VkCommandBuffer command, const VkSubpassEndInfo* info)
    {
        original(command, info);
        if (!Inside() && observer::Counting()) observer::Ended(command);
    }
};
struct ObservedBeginRenderingTag
{
    static void Call(PFN_vkCmdBeginRendering original, VkCommandBuffer command, const VkRenderingInfo* info)
    {
        if (Inside() || !info || !observer::Counting()) { original(command, info); return; }
        VkRenderingInfo edited;
        VkRenderingAttachmentInfo depth;
        original(command, observer::EditRendering(info, edited, depth));
        observer::RenderingBegins(command, *info);
    }
};
struct ObservedEndRenderingTag
{
    static void Call(PFN_vkCmdEndRendering original, VkCommandBuffer command)
    {
        original(command);
        if (!Inside() && observer::Counting()) observer::Ended(command);
    }
};
// One tag for every kind of draw: an indirect one counts as many as it may draw, an indirect-count one as one.
template<uint32_t Kind> struct ObservedDrawTag
{
    template<typename Fn, typename... Args> static void Call(Fn original, VkCommandBuffer command, Args... args)
    {
        if (observer::Counting() && !Inside()) observer::Drawing(command);
        original(command, args...);
        if (observer::Counting() && !Inside()) observer::Drawn(command, Count(args...));
    }
private:
    template<typename... Args> static uint32_t Count([[maybe_unused]] Args... args) noexcept
    {
        if constexpr (Kind == 1) return IndirectCount(args...);
        else return 1u;
    }
    static uint32_t IndirectCount(VkBuffer, VkDeviceSize, uint32_t draws, uint32_t) noexcept { return draws; }
};
struct ObservedDrawMultiTag
{
    static void Call(PFN_vkCmdDrawMultiEXT original, VkCommandBuffer command, uint32_t draws, const VkMultiDrawInfoEXT* info, uint32_t instances, uint32_t first, uint32_t stride)
    {
        if (observer::Counting() && !Inside()) observer::Drawing(command);
        original(command, draws, info, instances, first, stride);
        if (observer::Counting() && !Inside()) observer::Drawn(command, draws);
    }
};
struct ObservedDrawMultiIndexedTag
{
    static void Call(PFN_vkCmdDrawMultiIndexedEXT original, VkCommandBuffer command, uint32_t draws, const VkMultiDrawIndexedInfoEXT* info, uint32_t instances, uint32_t first,
        uint32_t stride, const int32_t* offset)
    {
        if (observer::Counting() && !Inside()) observer::Drawing(command);
        original(command, draws, info, instances, first, stride, offset);
        if (observer::Counting() && !Inside()) observer::Drawn(command, draws);
    }
};
struct ObservedClearAttachmentsTag
{
    static void Call(PFN_vkCmdClearAttachments original, VkCommandBuffer command, uint32_t count, const VkClearAttachment* attachments, uint32_t rects, const VkClearRect* areas)
    {
        original(command, count, attachments, rects, areas);
        if (!Inside() && observer::Counting()) observer::ClearedInside(command, count, attachments);
    }
};
struct ObservedClearDepthTag
{
    static void Call(PFN_vkCmdClearDepthStencilImage original, VkCommandBuffer command, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value,
        uint32_t ranges, const VkImageSubresourceRange* range)
    {
        original(command, image, layout, value, ranges, range);
        if (!Inside() && value && observer::Counting()) observer::ClearedDepth(image, value->depth);
    }
};
// The scene's sub-pixel jitter (vulkan_observer.h SetJitter): the viewports the game set, and which draws are the scene's.
struct ObservedPipelinesTag
{
    static VkResult Call(PFN_vkCreateGraphicsPipelines original, VkDevice device, VkPipelineCache cache, uint32_t count,
        const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
    {
        const VkResult result = original(device, cache, count, infos, allocator, pipelines);
        if (!Inside() && result >= VK_SUCCESS) observer::PipelinesCreated(device, count, infos, pipelines);
        return result;
    }
};
struct ObservedDestroyPipelineTag
{
    static void Call(PFN_vkDestroyPipeline original, VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator)
    {
        if (!Inside() && observer::Follows(device)) observer::PipelineDestroyed(pipeline);
        original(device, pipeline, allocator);
    }
};
struct ObservedBindPipelineTag
{
    static void Call(PFN_vkCmdBindPipeline original, VkCommandBuffer command, VkPipelineBindPoint point, VkPipeline pipeline)
    {
        original(command, point, pipeline);
        if (point == VK_PIPELINE_BIND_POINT_GRAPHICS && observer::Counting() && !Inside()) observer::PipelineBound(command, pipeline);
    }
};
struct ObservedViewportsTag
{
    static void Call(PFN_vkCmdSetViewport original, VkCommandBuffer command, uint32_t first, uint32_t count, const VkViewport* viewports)
    {
        original(command, first, count, viewports);
        if (observer::Counting() && !Inside()) observer::ViewportsSet(command, first, count, viewports, original, nullptr);
    }
};
struct ObservedViewportsCountTag
{
    static void Call(PFN_vkCmdSetViewportWithCountEXT original, VkCommandBuffer command, uint32_t count, const VkViewport* viewports)
    {
        original(command, count, viewports);
        if (observer::Counting() && !Inside()) observer::ViewportsSet(command, 0, count, viewports, nullptr, original);
    }
};
struct ObservedDepthTestTag
{
    static void Call(PFN_vkCmdSetDepthTestEnableEXT original, VkCommandBuffer command, VkBool32 on)
    {
        original(command, on);
        if (observer::Counting() && !Inside()) observer::DepthTestSet(command, on != VK_FALSE);
    }
};
struct ObservedDepthCompareTag
{
    static void Call(PFN_vkCmdSetDepthCompareOpEXT original, VkCommandBuffer command, VkCompareOp compare)
    {
        original(command, compare);
        if (observer::Counting() && !Inside()) observer::DepthCompareSet(command, compare);
    }
};
struct ExecuteCommandsTag
{
    static void Call(PFN_vkCmdExecuteCommands original, VkCommandBuffer primary, uint32_t count, const VkCommandBuffer* secondaries)
    {
        if (!Inside() && scene_feed::vulkan_front::WatchesSubmits())
            scene_feed::vulkan_front::Executing(primary, secondaries, count);
        if (!Inside() && observer::Counting()) observer::Executed(primary, secondaries, count);
        original(primary, count, secondaries);
    }
};


void Fill(std::vector<Entry>& entries) {
  Add<0, GipaTag, PFN_vkVoidFunction, VkInstance, const char*>(entries, "vkGetInstanceProcAddr", true);
  Add<1, GdpaTag, PFN_vkVoidFunction, VkDevice, const char*>(entries, "vkGetDeviceProcAddr", true);
  Add<2, EnumeratePhysicalTag, VkResult, VkInstance, uint32_t*, VkPhysicalDevice*>(entries, "vkEnumeratePhysicalDevices", true);
  Add<3, EnumerateDeviceExtensionsTag, VkResult, VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*>(
      entries, "vkEnumerateDeviceExtensionProperties", true);
  Add<4, CreateDeviceTag, VkResult, VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice*>(
      entries, "vkCreateDevice", true);
  Add<5, DestroyDeviceTag, void, VkDevice, const VkAllocationCallbacks*>(entries, "vkDestroyDevice", true);
  Add<6, GetQueueTag, void, VkDevice, uint32_t, uint32_t, VkQueue*>(entries, "vkGetDeviceQueue", true);
  Add<7, GetQueue2Tag, void, VkDevice, const VkDeviceQueueInfo2*, VkQueue*>(entries, "vkGetDeviceQueue2", true);
  Add<8, CreateSurfaceTag, VkResult, VkInstance, const VkWin32SurfaceCreateInfoKHR*, const VkAllocationCallbacks*, VkSurfaceKHR*>(
      entries, "vkCreateWin32SurfaceKHR", true);
  Add<9, DestroySurfaceTag, void, VkInstance, VkSurfaceKHR, const VkAllocationCallbacks*>(entries, "vkDestroySurfaceKHR", true);
  Add<10, CreateSwapchainTag, VkResult, VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*>(
      entries, "vkCreateSwapchainKHR", true);
  Add<11, DestroySwapchainTag, void, VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*>(entries, "vkDestroySwapchainKHR", true);
  Add<12, GetImagesTag, VkResult, VkDevice, VkSwapchainKHR, uint32_t*, VkImage*>(entries, "vkGetSwapchainImagesKHR", true);
  Add<13, AcquireTag, VkResult, VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*>(entries, "vkAcquireNextImageKHR", true);
  Add<14, Acquire2Tag, VkResult, VkDevice, const VkAcquireNextImageInfoKHR*, uint32_t*>(entries, "vkAcquireNextImage2KHR", true);
  Add<15, PresentTag, VkResult, VkQueue, const VkPresentInfoKHR*>(entries, "vkQueuePresentKHR", true);
  Add<16, DeviceWaitIdleTag, VkResult, VkDevice>(entries, "vkDeviceWaitIdle", true);
  Add<17, SetHdrMetadataTag, void, VkDevice, uint32_t, const VkSwapchainKHR*, const VkHdrMetadataEXT*>(entries, "vkSetHdrMetadataEXT", true);
  const bool observe = live::Config().observeVulkan;
  Add<20, QueueSubmitTag, VkResult, VkQueue, uint32_t, const VkSubmitInfo*, VkFence>(entries, "vkQueueSubmit", true);
  Add<21, QueueSubmit2Tag, VkResult, VkQueue, uint32_t, const VkSubmitInfo2KHR*, VkFence>(entries, "vkQueueSubmit2", true);
  Add<22, QueueSubmit2Tag, VkResult, VkQueue, uint32_t, const VkSubmitInfo2KHR*, VkFence>(entries, "vkQueueSubmit2KHR", true);
  Add<23, ExecuteCommandsTag, void, VkCommandBuffer, uint32_t, const VkCommandBuffer*>(entries, "vkCmdExecuteCommands", true);
  Add<24, ObservedCreateImageTag, VkResult, VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage*>(entries, "vkCreateImage", observe);
  Add<25, ObservedImageRequirementsTag, void, VkDevice, const VkDeviceImageMemoryRequirements*, VkMemoryRequirements2*>(entries, "vkGetDeviceImageMemoryRequirements", observe);
  Add<26, ObservedImageRequirementsTag, void, VkDevice, const VkDeviceImageMemoryRequirements*, VkMemoryRequirements2*>(entries, "vkGetDeviceImageMemoryRequirementsKHR", observe);
  Add<27, ObservedDestroyImageTag, void, VkDevice, VkImage, const VkAllocationCallbacks*>(entries, "vkDestroyImage", observe);
  Add<28, ObservedCreateViewTag, VkResult, VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView*>(entries, "vkCreateImageView", observe);
  Add<29, ObservedDestroyViewTag, void, VkDevice, VkImageView, const VkAllocationCallbacks*>(entries, "vkDestroyImageView", observe);
  Add<30, ObservedCreatePassTag, VkResult, VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkRenderPass*>(entries, "vkCreateRenderPass", observe);
  Add<31, ObservedCreatePass2Tag, VkResult, VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass*>(entries, "vkCreateRenderPass2", observe);
  Add<32, ObservedCreatePass2Tag, VkResult, VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass*>(entries, "vkCreateRenderPass2KHR", observe);
  Add<33, ObservedDestroyPassTag, void, VkDevice, VkRenderPass, const VkAllocationCallbacks*>(entries, "vkDestroyRenderPass", observe);
  Add<34, ObservedCreateFramebufferTag, VkResult, VkDevice, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkFramebuffer*>(entries, "vkCreateFramebuffer", observe);
  Add<35, ObservedDestroyFramebufferTag, void, VkDevice, VkFramebuffer, const VkAllocationCallbacks*>(entries, "vkDestroyFramebuffer", observe);
  Add<36, ObservedBeginTag, VkResult, VkCommandBuffer, const VkCommandBufferBeginInfo*>(entries, "vkBeginCommandBuffer", observe);
  Add<37, ObservedBeginPassTag, void, VkCommandBuffer, const VkRenderPassBeginInfo*, VkSubpassContents>(entries, "vkCmdBeginRenderPass", observe);
  Add<38, ObservedBeginPass2Tag, void, VkCommandBuffer, const VkRenderPassBeginInfo*, const VkSubpassBeginInfo*>(entries, "vkCmdBeginRenderPass2", observe);
  Add<39, ObservedBeginPass2Tag, void, VkCommandBuffer, const VkRenderPassBeginInfo*, const VkSubpassBeginInfo*>(entries, "vkCmdBeginRenderPass2KHR", observe);
  Add<40, ObservedEndPassTag, void, VkCommandBuffer>(entries, "vkCmdEndRenderPass", observe);
  Add<41, ObservedEndPass2Tag, void, VkCommandBuffer, const VkSubpassEndInfo*>(entries, "vkCmdEndRenderPass2", observe);
  Add<42, ObservedEndPass2Tag, void, VkCommandBuffer, const VkSubpassEndInfo*>(entries, "vkCmdEndRenderPass2KHR", observe);
  Add<43, ObservedBeginRenderingTag, void, VkCommandBuffer, const VkRenderingInfo*>(entries, "vkCmdBeginRendering", observe);
  Add<44, ObservedBeginRenderingTag, void, VkCommandBuffer, const VkRenderingInfo*>(entries, "vkCmdBeginRenderingKHR", observe);
  Add<45, ObservedEndRenderingTag, void, VkCommandBuffer>(entries, "vkCmdEndRendering", observe);
  Add<46, ObservedEndRenderingTag, void, VkCommandBuffer>(entries, "vkCmdEndRenderingKHR", observe);
  Add<47, ObservedDrawTag<0>, void, VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t>(entries, "vkCmdDraw", observe);
  Add<48, ObservedDrawTag<0>, void, VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t>(entries, "vkCmdDrawIndexed", observe);
  Add<49, ObservedDrawTag<1>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawIndirect", observe);
  Add<50, ObservedDrawTag<1>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawIndexedIndirect", observe);
  Add<51, ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawIndirectCount", observe);
  Add<52, ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawIndirectCountKHR", observe);
  Add<53, ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawIndexedIndirectCount", observe);
  Add<54, ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawIndexedIndirectCountKHR", observe);
  Add<55, ObservedDrawTag<0>, void, VkCommandBuffer, uint32_t, uint32_t, uint32_t>(entries, "vkCmdDrawMeshTasksEXT", observe);
  Add<56, ObservedDrawTag<1>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawMeshTasksIndirectEXT", observe);
  Add<57, ObservedDrawTag<0>, void, VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t>(entries, "vkCmdDrawMeshTasksIndirectCountEXT", observe);
  Add<58, ObservedDrawMultiTag, void, VkCommandBuffer, uint32_t, const VkMultiDrawInfoEXT*, uint32_t, uint32_t, uint32_t>(entries, "vkCmdDrawMultiEXT", observe);
  Add<59, ObservedDrawMultiIndexedTag, void, VkCommandBuffer, uint32_t, const VkMultiDrawIndexedInfoEXT*, uint32_t, uint32_t, uint32_t, const int32_t*>(entries, "vkCmdDrawMultiIndexedEXT", observe);
  Add<60, ObservedClearAttachmentsTag, void, VkCommandBuffer, uint32_t, const VkClearAttachment*, uint32_t, const VkClearRect*>(entries, "vkCmdClearAttachments", observe);
  Add<61, ObservedClearDepthTag, void, VkCommandBuffer, VkImage, VkImageLayout, const VkClearDepthStencilValue*, uint32_t, const VkImageSubresourceRange*>(entries, "vkCmdClearDepthStencilImage", observe);
  Add<62, ObservedPipelinesTag, VkResult, VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*>(entries, "vkCreateGraphicsPipelines", observe);
  Add<63, ObservedDestroyPipelineTag, void, VkDevice, VkPipeline, const VkAllocationCallbacks*>(entries, "vkDestroyPipeline", observe);
  Add<64, ObservedBindPipelineTag, void, VkCommandBuffer, VkPipelineBindPoint, VkPipeline>(entries, "vkCmdBindPipeline", observe);
  Add<65, ObservedViewportsTag, void, VkCommandBuffer, uint32_t, uint32_t, const VkViewport*>(entries, "vkCmdSetViewport", observe);
  Add<66, ObservedViewportsCountTag, void, VkCommandBuffer, uint32_t, const VkViewport*>(entries, "vkCmdSetViewportWithCount", observe);
  Add<67, ObservedViewportsCountTag, void, VkCommandBuffer, uint32_t, const VkViewport*>(entries, "vkCmdSetViewportWithCountEXT", observe);
  Add<68, ObservedDepthTestTag, void, VkCommandBuffer, VkBool32>(entries, "vkCmdSetDepthTestEnable", observe);
  Add<69, ObservedDepthTestTag, void, VkCommandBuffer, VkBool32>(entries, "vkCmdSetDepthTestEnableEXT", observe);
  Add<70, ObservedDepthCompareTag, void, VkCommandBuffer, VkCompareOp>(entries, "vkCmdSetDepthCompareOp", observe);
  Add<71, ObservedDepthCompareTag, void, VkCommandBuffer, VkCompareOp>(entries, "vkCmdSetDepthCompareOpEXT", observe);
}

bool Install() noexcept {
#ifdef _WIN64
  const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
#else   // 32-bit games: ours can have that name (game32/dll32.cpp)
  const HMODULE loader = single_module::LoadSystemModule(L"vulkan-1.dll");
#endif
  if (loader == nullptr) return false;
  const MH_STATUS ready = MH_Initialize();
  if (ready != MH_OK && ready != MH_ERROR_ALREADY_INITIALIZED) return false;
  HMODULE pinned = nullptr;  // the hooks stay for the process, in both modules
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(loader), &pinned);
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&Install), &pinned);
  try {
    std::vector<Entry>& entries = Entries();
    Fill(entries);
    std::vector<void*> targets;
    std::wstring missing;
    for (Entry& entry : entries) {
      void* const target = reinterpret_cast<void*>(GetProcAddress(loader, entry.name));
      if (target == nullptr) continue;  // an extension's: only the resolvers hand it out
      void* original = nullptr;
      if (MH_CreateHook(target, entry.hook, &original) != MH_OK) {
        missing += (missing.empty() ? L"" : L" ") + std::wstring(entry.name, entry.name + std::strlen(entry.name));
        continue;
      }
      entry.real->store(original, std::memory_order_release);
      entry.exported = true;
      targets.push_back(target);
    }
    g_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(Hooked<0, GipaTag, PFN_vkVoidFunction, VkInstance, const char*>::real.load());
    // One transaction: enabling them one by one would stop the game's threads once for each.
    for (void* target : targets) MH_QueueEnableHook(target);
    if (g_gipa == nullptr || MH_ApplyQueued() != MH_OK) return false;
    for (const Entry& entry : entries)
      if (entry.exported) front::EntryWrapped(entry.name);
    single_module::Log((L"SceneFeed: " + std::to_wstring(targets.size()) + L" Vulkan functions hooked" +
                        (missing.empty() ? L"" : L"; not hooked: " + missing)).c_str());
    return true;
  } catch (...) { return false; }
}
}  // namespace

namespace mfgunlock::scenefeed {
bool BeginVulkan(uint32_t& version) noexcept {
  const auto& host = callbacks();
  if (host.wanted == nullptr || !host.wanted() || single_overlay::native::InsideLoader()) return false;
  single_overlay::graphics_api::Note(single_overlay::graphics_api::kVulkan);
  if (!live::VulkanPrepared()) return false;
  static const bool installed = Install();
  if (!installed) return false;
  g_active.store(true);
  // ReShade's create_device names Vulkan versions as major << 12 | minor << 8.
  if (version < 0x1200) version = 0x1200;
  g_version.store(VK_MAKE_API_VERSION(0, version >> 12, (version >> 8) & 0xF, 0));
  return true;
}
bool VulkanServed() noexcept { return g_active.load(); }
}  // namespace mfgunlock::scenefeed
