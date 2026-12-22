// SPDX-License-Identifier: MIT
#pragma once
// The feed's XeMFG seat, on MFG Unlock's XeMFG (CUDA) backend. The XeMFG kernels behind Streamline are MFG Unlock's
// own DLSS-G option and need nothing from the feed: it only sees a DLSS-G seat then.
#include "scene_feed/live_types.h"
#include <cstdint>
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
namespace xess_d3d12
{
bool Enabled() noexcept;
inline bool RouteFitsBehindStreamline(ID3D12Device*) noexcept { return false; }
inline bool PrepareBehindStreamline(ID3D12Device*) noexcept { return false; }
enum class SceneTag { eTagged, eYielded, eIdle };
SceneTag TagSceneFrame(ID3D12GraphicsCommandList* list, const scene_feed::live::FeedFrame& frame, uint64_t& submission) noexcept;
void CancelSceneFrame(uint64_t submission) noexcept;
}
