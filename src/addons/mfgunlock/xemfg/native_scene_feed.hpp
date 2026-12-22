// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: games without DLSS (../scene_feed/feed_host.hpp). The feed's depth and vectors, or those of a game's own FSR
// or XeSS call, as one source frame of the XeMFG output.
#include "../scene_feed/feed_host.hpp"

struct ID3D12GraphicsCommandList;
namespace mfgunlock::xemfg::native {
void InstallForScene() noexcept;  // the factory hooks, before a Vulkan game gets its chain
}
namespace mfgunlock::xemfg::native::scene {
// On `list`. False: the output takes its frames from somewhere else. `submission` names the frame for Cancel.
bool Tag(ID3D12GraphicsCommandList* list,const scenefeed::XemfgFrame& frame,uint64_t& submission) noexcept;
// The list the frame was recorded on will not run.
void Cancel(uint64_t submission) noexcept;
// The active output's depth convention: 1 reversed, 0 not, -1 no output.
int Reversed() noexcept;
}
