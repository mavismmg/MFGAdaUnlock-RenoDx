#pragma once
// SceneFeed live: the Vulkan front of the bridge (V1.8.1). A Vulkan game, or a DirectX 8 or 9 game on DXVK, gets a
// DirectX 12 presentation chain, so the feed, the seats and the menu serve it as they serve a DirectX 11 game.
//
// The game holds a VkSwapchainKHR of ours. Its images are DirectX 12 textures shared with the game's device, so the
// game draws straight into what the DirectX 12 half (bridge_back.h) presents: there is no second Vulkan swap chain, no
// hidden window and no copy between the two APIs. Two fences cross as timeline semaphores:
//   shared     raised by the game's present queue once its semaphores are met; the bridge queue waits for it
//   released   raised by the bridge queue once nothing of a frame reads its image any more; an acquire waits for it
// The game leaves an image in PRESENT_SRC_KHR, which is DirectX 12's COMMON/PRESENT, so nothing is recorded for the
// handover. The acquire's submission runs on a queue of ours (PrepareDevice adds one): the game's queues are its own to
// synchronize.
//
// The chain outlives the game's handle: a game that destroys its swap chain and makes the next one (DXVK at every
// resize) keeps the DirectX 12 chain, which is resized. It goes with the surface, the device, or a chain the front
// does not take.
//
// The menu's resolver wrappers (overlay_vulkan.cpp) call in here, and live::CreateVulkan decides which games it takes.
// Everything fails closed: a device or a chain that does not meet a requirement stays the game's own.
#include "scene_feed/live_policy.h"
#include <Windows.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace xess_vulkan { struct DlssInputs; }

namespace scene_feed::vulkan_front
{
// ---- the instance and the device. Called only for a process whose chains the feed would take (live::VulkanPrepared).
// vkCreateInstance: Vulkan 1.2 for a game that asked for less, where the loader has it (sharing with DirectX 12 and
// timeline semaphores). `storage` keeps the edited structures alive for the call.
struct InstanceEdit
{
    VkInstanceCreateInfo info{};
    VkApplicationInfo application{};
};
const VkInstanceCreateInfo* PrepareInstance(const VkInstanceCreateInfo* info, PFN_vkGetInstanceProcAddr loader,
    InstanceEdit& storage) noexcept;
// Device extensions left out of what the game is told the device has: each passes swap chain handles to entry points a
// chain of ours does not answer. All are optional to a game (DXVK 2.7 takes every one of them as optional).
bool HiddenExtension(const char* name) noexcept;

class DeviceEdit;
struct DeviceEditDeleter { void operator()(DeviceEdit* edit) const noexcept; };
using DeviceEditPtr = std::unique_ptr<DeviceEdit, DeviceEditDeleter>;
// vkCreateDevice: sharing with DirectX 12, timeline semaphores and one queue more. Null (the reason is logged): the
// device is created as the game asked and its chains stay native. `gipa` is the loader's own.
DeviceEditPtr PrepareDevice(VkInstance instance, uint32_t instanceVersion, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice physical,
    const VkDeviceCreateInfo* info) noexcept;
const VkDeviceCreateInfo* EditedInfo(const DeviceEdit* edit, const VkDeviceCreateInfo* original) noexcept;
// The driver refused the edited device: what was raised in the game's own structures goes back.
void DeviceCreationFailed(DeviceEdit* edit) noexcept;
void DeviceCreated(DeviceEditPtr edit, VkDevice device) noexcept;
void DeviceDestroying(VkDevice device) noexcept;
// A device of the game's is ready for our chain: the game renders with Vulkan.
bool DeviceReady() noexcept;
void SurfaceDestroyed(HWND window) noexcept;

// vkGetDeviceQueue: the family of a queue the game presents on, for the observer's conversions there.
void QueueSeen(VkDevice device, uint32_t family, VkQueue queue) noexcept;
// Whether the observer has what it needs on this device.
bool CanObserve(VkDevice device) noexcept;

// Held around the game's vkDeviceWaitIdle, which needs every queue of the device, ours too, to be left alone meanwhile.
struct DeviceState;
struct QueueHold
{
    std::shared_ptr<DeviceState> device;
    std::unique_lock<std::mutex> lock;
};
QueueHold HoldQueue(VkDevice device) noexcept;

// The resolver wrapped one of the entry points a handle of ours reaches. No chain is taken until all of them were.
void EntryWrapped(const char* name) noexcept;

// ---- the chain
struct Request
{
    VkDevice device = VK_NULL_HANDLE;
    const VkSwapchainCreateInfoKHR* info = nullptr;
    HWND window = nullptr;
    bool nativeOnWindow = false;    // a chain of the driver's own is still on that window
    live_policy::Seat seat = live_policy::Seat::eNone;
    bool hdr10 = true;              // bridge::Request::hdr10: FP16 presented as HDR10
};
// True: *chain is ours. False: `why` names the step and nothing of the front's is left on the window, so the caller can
// make the game's native chain there.
bool Create(const Request& request, VkSwapchainKHR* chain, const char*& why) noexcept;
// Lets go of the window before a native chain is made on it. True: `old` was ours, and must not reach the driver.
bool GiveBack(HWND window, VkSwapchainKHR old) noexcept;
// Whether the bridge that is active is this one, and the feed's log line for it.
bool Active() noexcept;
void Describe(char* text, size_t count) noexcept;
// MFG Unlock: a 32-bit game's front is in the game's own process (game32/serve64.cpp). To the feed it is this one while
// `describe` is set.
void RemoteActive(void (*describe)(char* text, size_t count) noexcept) noexcept;

// The swap chain entry points. False: the handle is not ours and the call is the driver's.
bool Destroy(VkDevice device, VkSwapchainKHR chain) noexcept;
bool GetImages(VkSwapchainKHR chain, uint32_t* count, VkImage* images, VkResult& result) noexcept;
bool Acquire(VkSwapchainKHR chain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index, VkResult& result) noexcept;
bool Present(VkQueue queue, const VkPresentInfoKHR* info, VkResult& result) noexcept;
bool SetHdrMetadata(VkSwapchainKHR chain, const VkHdrMetadataEXT& metadata) noexcept;

// ---- the game's upscaler inputs (vulkan_input_ring.h): copied at its call for the present that shows the frame.
// Whether a call made now would be copied, and copying one: on the game's open command buffer, before the upscaler's own
// work. `runtime`: game_inputs::Runtime.
bool TakesInputs() noexcept;
bool RecordInputs(VkCommandBuffer command, const xess_vulkan::DlssInputs& inputs, uint32_t runtime) noexcept;
// The game's submissions, one batch a call before it reaches the driver, and its vkCmdExecuteCommands. Only once an input
// was recorded.
bool WatchesSubmits() noexcept;
void Submitting(VkQueue queue, const VkCommandBuffer* commands, uint32_t count, const VkSemaphore* signals, uint32_t signalCount) noexcept;
void Executing(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept;
// vkBeginCommandBuffer, while something the observer found is copied (vulkan_observer.h).
void CommandBegun(VkCommandBuffer command) noexcept;
}
