#pragma once
// SceneFeed Step 0: a read-only census of how a DirectX 11 game renders, so an offline analyzer
// (tests/analyze_scenefeed_census.py) can tell whether depth and motion could be recovered from it.
//
// Off unless asked for: env RTXMFG_SCENEFEED_CENSUS=1, or [SceneFeed] Census=1 in RTX40MFG-UI.ini in MFG-Unlocker beside the game.
// Refused outright when anti-cheat is running in the process. It generates nothing and changes no game state. On a sampled frame
// (one in a few hundred) it reads the context's bindings with the API's own getters and copies a few textures into staging
// resources of its own; on every other frame each hooked context call costs one atomic load and an increment.
#include <Windows.h>
#include <dxgi.h>
#include <cstdint>
#include <string>

namespace scene_feed::census
{
// After the menu proxy wrapped a DirectX 11 game's swap chain. `chain` is the chain behind the proxy; `device` is the
// creation's device argument. One chain at a time is observed.
void Attach(IDXGISwapChain* chain, IUnknown* device) noexcept;
void Detach(IDXGISwapChain* chain) noexcept;
// Around the next layer's Present on that chain, for a real present only. BeforePresent runs before the menu draws, so no
// menu is ever part of the data.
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
