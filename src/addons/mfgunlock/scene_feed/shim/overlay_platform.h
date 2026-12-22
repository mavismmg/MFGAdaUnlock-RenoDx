// SPDX-License-Identifier: MIT
#pragma once
// Set around the feed's own DXGI and D3D12 work, so MFG Unlock's factory detour passes it through.
namespace single_overlay
{
inline thread_local bool gInsideOverlay = false;
struct InternalScope
{
    bool previous = gInsideOverlay;
    InternalScope() noexcept { gInsideOverlay = true; }
    ~InternalScope() { gInsideOverlay = previous; }
};
}
