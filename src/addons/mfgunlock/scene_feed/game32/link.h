// SPDX-License-Identifier: MIT
#pragma once
// 32-bit games: what the game's process and the 64-bit helper say to each other.
//
// NVIDIA's frame generation exists for 64-bit programs only. In a 32-bit game on DXVK the Vulkan front, its observer and
// the DirectX 12 half of the bridge run as they do in a 64-bit one, up to the presentation chain: that is an object
// (chain32.cpp) whose buffers are shared textures. The helper (serve64.cpp, in the 64-bit MFG Unlock) copies them into a
// real chain on the game's window, where the feed and the generator work as in any bridged game.
//
// One request at a time: the game's side fills `ask`, raises the ask event and waits for the answer event or the end of
// the helper's process. Images are handed over on the GPU by two fences the game's side makes. Handles are the helper's:
// the game's side duplicates them into its process. No pointers and no size_t: both builds see the same bytes.
#include <cstddef>
#include <cstdint>

namespace scene_feed::game32
{
inline constexpr uint32_t kVersion = 3;
inline constexpr uint32_t kBuffers = 3;      // bridge::kPresentBuffers
inline constexpr uint32_t kDrops = 16;
inline constexpr uint32_t kInputs = 64;
inline constexpr int32_t kInputScale = 65536;

enum class Ask : uint32_t
{
    eNone,
    eWarm,          // luid: the device and Streamline, before there is a chain (seconds)
    eOpen,          // chain, buffers, fences
    eResize,        // chain, buffers
    ePresent,       // frame
    eCheckSpace,    // space -> support
    eSetSpace,      // space
    eHdr,           // hdr: DXGI_HDR_METADATA_HDR10; type
    eClose,
    eQuit,
};
struct Chain
{
    uint64_t window;
    uint32_t width, height, format, reserved;
    uint64_t buffers[kBuffers];
    uint64_t drawn, shown;          // fences: the game's side is done with a frame, and the helper is
};
// A texture of the capture. `handle` only the first time `id` is named.
struct Texture
{
    uint64_t handle;
    uint32_t id, format, width, height, fresh, draws;
    uint64_t key;
};
struct Frame
{
    uint64_t number;                // both fences' value for this frame
    uint32_t buffer, sync, flags, drops;
    uint32_t drop[kDrops];          // capture textures the game's side let go of
    Texture depth, velocity;
    uint32_t reversedKnown, reversed;
    uint32_t depthTargets, velocityCandidates;
    uint32_t gameInput, jitterDeclared, gameReset;
    float scaleX, scaleY, jitterX, jitterY;     // the call's own where jitterDeclared, else the observer's
    uint32_t jittered;              // the observer's: 0 not moved, 1 moved, 2 by more than one offset
};
// A keyboard or mouse message of the game's window, for the panel. The place is in parts of the window (kInputScale: all).
struct Input
{
    uint32_t message, first, time;
    int32_t x, y;
};
enum Blocked : uint32_t { eMouse = 1, eKeyboard = 2, eWarp = 4 };   // what the panel keeps from the game
struct Shared
{
    uint32_t version, size;
    Ask ask;
    int32_t result;                 // HRESULT
    uint8_t luid[8];
    Chain chain;
    Frame frame;
    uint32_t space, support, hdrType, shown;    // shown: frames the generator showed for the last one
    uint8_t hdr[32];
    char why[96];                   // the step a failed request stopped at
    uint32_t inputs, blocked;       // with ePresent: the events since the last one; the answer
    uint32_t jitter, reserved;      // the answer to ePresent: the game's side is to move the scene (vulkan_observer::SetJitter)
    Input input[kInputs];
};
static_assert(offsetof(Shared, chain) == 24 && sizeof(Chain) == 64 && sizeof(Texture) == 40 && sizeof(Frame) == 216);
static_assert(sizeof(Shared) == 24 + 64 + 216 + 16 + 32 + 96 + 16 + 20 * kInputs);
}
