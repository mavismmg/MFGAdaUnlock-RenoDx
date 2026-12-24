// SPDX-License-Identifier: MIT
// 32-bit games: the feed's decisions that fall in the game's process. Everything else of the feed is the helper's.
#include "live32.h"
#include "chain32.h"
#include "scene_feed/bridge_back.h"
#include "scene_feed/seat_dlssg.h"
#include "single_module.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace scene_feed::live
{
const live_policy::Settings& Config() noexcept
{
    static const live_policy::Settings settings;
    return settings;
}
bool VulkanPrepared() noexcept { return true; }

bool CreateVulkan(const vulkan_front::Request& asked, VkSwapchainKHR* chain) noexcept
{
    if (!asked.info || !chain || !asked.window || !game32::Ready()) return false;
    if (GetWindowLongPtrW(asked.window, GWL_STYLE) & WS_CHILD) return false;
    vulkan_front::Request request = asked;
    // The generator is the helper's choice. On this side the seat is only a plain device's.
    request.seat = live_policy::Seat::eXemfg;
    request.hdr10 = Config().hdr10;
    const char* why = "";
    if (vulkan_front::Create(request, chain, why)) return true;
    bridge::Log(L"the game's chain stays its own: %hs (%ux%u format=%d)", why, asked.info->imageExtent.width, asked.info->imageExtent.height,
        int(asked.info->imageFormat));
    return false;
}
}

namespace scene_feed::game32
{
void DeviceMade(PFN_vkGetInstanceProcAddr gipa, VkInstance instance, VkPhysicalDevice physical) noexcept
{
    const auto query = gipa ? reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(instance, "vkGetPhysicalDeviceProperties2")) : nullptr;
    if (!query) return;
    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    query(physical, &properties);
    if (!id.deviceLUIDValid) return;
    LUID luid{};
    std::memcpy(&luid, id.deviceLUID, sizeof(luid));
    Launch(luid);
}

bool TakeOver(VkSwapchainKHR chain) noexcept
{
    static std::mutex mutex;
    static std::vector<VkSwapchainKHR> asked;   // each is asked for once: a chain refused stays the driver's
    static uint32_t presents = 0;
    try {
        std::lock_guard lock(mutex);
        if (asked.size() >= 4 || ++presents % 16 || !Ready()) return false;
        for (const VkSwapchainKHR one : asked) if (one == chain) return false;
        asked.push_back(chain);
        bridge::Log(L"the game is asked to make its chain again, for the helper's");
        return true;
    } catch (...) { return false; }
}
}

// Streamline's seat exists in the helper only.
namespace scene_feed::seat_dlssg
{
bool Started() noexcept { return false; }
ID3D12Device* Device() noexcept { return nullptr; }
bool Start(ID3D12Device*, bool, const char*& why) noexcept { why = "not_in_a_32_bit_process"; return false; }
}
