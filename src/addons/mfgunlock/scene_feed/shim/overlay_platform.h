// SPDX-License-Identifier: MIT
#pragma once
#include <Windows.h>
// Set around the feed's own DXGI and D3D12 work, so MFG Unlock's factory detour passes it through.
namespace single_overlay
{
// A posted message the feed waits for (Streamline's latency ping), seen on the game window's thread before the game
// takes it. The window comes from latency_probe::WatchInput (shim_impl.cpp).
using MessageSeen = void (*)() noexcept;
void WatchMessage(UINT message, MessageSeen seen) noexcept;
inline thread_local bool gInsideOverlay = false;
struct InternalScope
{
    bool previous = gInsideOverlay;
    InternalScope() noexcept { gInsideOverlay = true; }
    ~InternalScope() { gInsideOverlay = previous; }
};
}
