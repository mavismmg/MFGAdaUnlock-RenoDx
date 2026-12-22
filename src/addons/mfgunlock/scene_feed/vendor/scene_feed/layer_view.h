#pragma once
// SceneFeed live, the layer view (layerview.1, V1.8): what the feed hands its frame generator, drawn over the frame about
// to be presented, so a player or tester can see whether the right layers reach it ([SceneFeed] LayerView, the menu's
// Advanced section):
//   depth   the generator's depth: red is near, through yellow, green and blue to violet far away (a log scale of how
//           near, four decades of it), black the far plane (sky, nothing drawn). Grey stripes: no scene depth (a flat
//           far plane is fed). A depth whose direction is not known is shown as stored, white for 1.
//   motion  the generator's motion vectors: the hue is the direction a point moves (red right, yellow-green up, cyan
//           left, violet down), the brightness how far, black still. Needles on a grid run from where a point is now
//           (the dot) back to where it was in the frame before.
//   check   the vectors against how the picture moved since the frame before: green where taking the frame before
//           from where the vectors say explains this frame, red where it explains it worse than "nothing moved",
//           yellow between, grey where nothing changed. The game's interface shows red where the scene moves under it.
//   grid    the picture, depth, motion and check, each a quarter of the screen (in that order, left to right, top to
//           bottom).
// It reads the composer's outputs the presented image's way up (live::FeedFrame::screenDepth / screenMotion where
// there are) and the frame itself, so it shows exactly what the generator is given, on the frames it is given them.
//
// One pixel-shader pass on the feed's list, before the seat's BeforePresent: the frame is copied first (the copy is
// both what the view reads and, for the DLSS-G seat, the HUD-less image: what differs from it, the view and the menu
// drawn after it, is then kept still in generated frames), the view is drawn over the back buffer, and every texture
// is left in the state it came in. Its colours are written in the chain's encoding (live_policy::ViewEncoding), so an
// HDR chain shows them at about 160 nits. The build embeds both passes from shaders/view.hlsl.
//
// Called with the feed's lock held, from the presenting thread; nothing here locks.
#include "live_policy.h"
#include <Windows.h>
#include <d3d12.h>
#include <cstdint>

namespace scene_feed::layer_view
{
// Descriptor blocks, one per recording slot of the caller (live.cpp kLists): a list still in flight keeps its own.
inline constexpr uint32_t kSlots = 8;

struct Inputs
{
    live_policy::LayerView view = live_policy::LayerView::eOff;
    uint32_t opacityPercent = live_policy::kLayerViewOpacityMax;   // single views; the grid is opaque
    live_policy::ViewEncoding encoding = live_policy::ViewEncoding::eSdr;
    // The frame about to be presented, in `backBufferState`, and left in it.
    ID3D12Resource* backBuffer = nullptr;
    D3D12_RESOURCE_STATES backBufferState = D3D12_RESOURCE_STATE_PRESENT;
    // The generator's depth (R32_FLOAT) and motion vectors (R16G16_FLOAT, pixels at their size, current -> previous, +Y
    // down), lying as the presented image does, in NON_PIXEL_SHADER_RESOURCE and left in it. Null: none this frame.
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    uint32_t feedWidth = 0, feedHeight = 0;
    bool sceneDepth = false;               // false: the depth holds a flat far plane, not the scene's
    bool reversedKnown = false, reversed = false;
    // The caller's recording slot (< kSlots) and frame number: the check compares this frame with the one numbered one
    // less, and with nothing when that frame was not viewed.
    uint32_t slot = 0;
    uint64_t frame = 0;
};

struct Outcome
{
    bool drawn = false;
    // The frame as it was before the view went over it (the back buffer's size and format), resting in
    // NON_PIXEL_SHADER_RESOURCE, untouched until the Record after next: a HUD-less image for a frame generator.
    ID3D12Resource* before = nullptr;
    const char* why = "";                  // not drawn: the step that refused ("off", "format", "pipeline", ...)
};

// Records the view into `list` (open, of `device`'s). False: nothing was recorded (`out.why` says why).
bool Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Inputs& in, Outcome& out) noexcept;
// Whether textures or pipelines are held (Release frees them).
bool Holding() noexcept;
// Lets go of everything; the caller has waited for every list that used it. The next Record starts again.
void Release() noexcept;
}
