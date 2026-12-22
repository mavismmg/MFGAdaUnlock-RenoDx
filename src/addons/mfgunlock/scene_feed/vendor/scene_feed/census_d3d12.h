#pragma once
// SceneFeed Step 0: a read-only census of how a DirectX 12 game renders, so an offline analyzer
// (tests/analyze_scenefeed_census.py) can tell whether depth and motion could be recovered from it.
//
// Off unless asked for: env RTXMFG_SCENEFEED_CENSUS=1, or [SceneFeed] Census=1 in RTX40MFG-UI.ini in MFG-Unlocker beside the game. Off means no
// hooks and no allocation. Refused outright when anti-cheat is running in the process. It generates nothing and changes no game
// state: on the game's command lists it records only resource barriers and copies, and every resource goes back to the state it
// was found in. A frame that isn't sampled costs one atomic load and an increment per hooked call; creating views and mapping
// buffers additionally update a lookup table.
#include <Windows.h>
#include <dxgi.h>
#include <cstdint>
#include <string>

namespace scene_feed::census12
{
// From the D3D12CreateDevice gateway, as early as possible: views and mappings are made long before the first frame.
void OnDevice(IUnknown* device) noexcept;
// After the menu proxy wrapped a DirectX 12 game's swap chain. `chain` is the chain behind the proxy; `queue` is the creation's
// queue argument. One chain at a time is observed.
void Attach(IDXGISwapChain* chain, IUnknown* queue) noexcept;
void Detach(IDXGISwapChain* chain) noexcept;
// Around the next layer's Present on that chain, for a real present only. BeforePresent runs before the menu draws, so no menu
// is ever part of the data.
void BeforePresent(IDXGISwapChain* chain) noexcept;
void AfterPresent(IDXGISwapChain* chain) noexcept;

#if defined(MFG_SCENEFEED_TESTING)
namespace testing
{
struct Options
{
    std::wstring root;
    uint32_t timelineEveryFrames = 5;
    double firstBurstSeconds = 0.0;
    double burstEverySeconds = 0.0;
    uint32_t maxBursts = 2;
};
void Force(const Options& options) noexcept;
std::wstring OutputFolder() noexcept;
// Returns once everything queued so far has reached the disk.
void WaitForWriter() noexcept;
}
#endif
}
