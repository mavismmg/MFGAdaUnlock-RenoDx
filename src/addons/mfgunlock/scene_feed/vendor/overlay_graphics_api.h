#pragma once
#include <atomic>
#include <cstdint>

// dx11menu.1: the graphics APIs the application uses, as the menu's own routes observe them. Bookkeeping only: the
// DirectX 11 menu exists only in a DirectX 11 application; a D3D12 or Vulkan route never changes.
//   kD3D11: a D3D11 device returned by the application's D3D11CreateDevice(AndSwapChain) gateway.
//   kD3D12: a D3D12 device returned by the D3D12CreateDevice gateway, or a D3D12 queue's swapchain creation.
//   kD3D12Chain: a D3D12 queue's swapchain creation, so the application presents in D3D12 (dx12helper.1).
//   kVulkan: a Vulkan instance or device created through the menu's Vulkan entries.
//   kD3D12Linked / kVulkanLinked: the main executable imports D3D12CreateDevice / vkCreateInstance and neither
//   D3D11 creation entry (a D3D12 or Vulkan game from its first instruction).
namespace single_overlay::graphics_api
{
inline constexpr uint32_t kD3D11 = 1u, kD3D12 = 2u, kVulkan = 4u, kD3D12Linked = 8u, kVulkanLinked = 16u,
    kD3D12Chain = 32u;
inline std::atomic<uint32_t> gSeen{0};
inline std::atomic<uint32_t> gFirst{0};

inline void Note(uint32_t api) noexcept
{
    uint32_t none = 0;
    gFirst.compare_exchange_strong(none, api, std::memory_order_acq_rel);
    gSeen.fetch_or(api, std::memory_order_acq_rel);
}
inline uint32_t Seen() noexcept { return gSeen.load(std::memory_order_acquire); }
inline uint32_t First() noexcept { return gFirst.load(std::memory_order_acquire); }
// No D3D12 or Vulkan use has been seen, linked or created, before or after a D3D11 one.
inline bool D3D11Application() noexcept { return !(Seen() & ~kD3D11); }

// dx12helper.1: whether the application's D3D11 swapchains are the game's. A game that made its D3D11 device first may
// make a D3D12 one for its upscaler and still present in D3D11 (Metro Last Light Redux runs DLSS and FSR that way,
// GitHub 252), so that device alone does not count against it. A D3D12 swapchain, Vulkan, an executable that links
// D3D12 or Vulkan creation only, and a D3D12 device made before the D3D11 one do.
constexpr bool PresentsD3D11(uint32_t seen, uint32_t first) noexcept
{
    if (seen & ~(kD3D11 | kD3D12)) return false;
    return !(seen & kD3D12) || first == kD3D11;
}
// First is published before Seen (Note), so a D3D12 bit read here has its order.
inline bool D3D11Game() noexcept { const uint32_t seen = Seen(); return PresentsD3D11(seen, First()); }
// Such a game, with its D3D12 device: for the log.
inline bool D3D12Helper() noexcept { return (Seen() & kD3D12) && D3D11Game(); }
}
