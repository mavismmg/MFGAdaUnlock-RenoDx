#pragma once
// SceneFeed live: what the menu's DXGI layer (overlay_dxgi_proxy.cpp) offers the feed's modules.
#include <Windows.h>
#include <dxgi1_6.h>

namespace scene_feed::live_host
{
// The presentation chain for a bridged DirectX 11 game, created on the bridge's `queue` exactly as a DirectX 12
// game's own creation on this factory would be: through the menu's factory proxy, so the seat the feed chose takes
// it (the XeMFG host, or the private Streamline) and the menu attaches. `factory` is native. The chain returned is
// what a DirectX 12 game would have received; its Present runs the feed (live::BeforePresent / AfterPresent).
HRESULT CreatePresentChain(IDXGIFactory2* factory, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain1** chain) noexcept;

// A plain DirectX 11 swap chain on a hidden window, for the bridge's stand-in back buffer: created beneath every
// layer of the mod (no menu, no census, no bridge).
HRESULT CreateHiddenChain(IDXGIFactory2* factory, IUnknown* device, HWND hidden, const DXGI_SWAP_CHAIN_DESC1& desc,
    IDXGISwapChain1** chain) noexcept;
}
