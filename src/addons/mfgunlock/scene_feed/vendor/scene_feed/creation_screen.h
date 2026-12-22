#pragma once
// gameprofile.4 (V1.8.1): Creation Engine renders at the picked DLSS mode's size through its own dynamic resolution, and
// its camera offset is read where the engine keeps it (creation_policy.h says how both are told). Found by what the code
// and the values look like, never by an address or the game's version; what is not found leaves the game alone, with the
// reason in the log.
//
// Two values of the engine's are touched: the override of its resolution ratios, one float it reads each frame, set while
// DLSS fills the screen from the smaller picture and to the full size otherwise. Nothing is written to a file, and no
// code is changed.
#include <cstdint>

namespace scene_feed::creation_screen
{
// Starts the search on a thread of its own, once a process (discovery.cpp, when the card names the engine).
void Start() noexcept;
// gameprofile.7: the frame rate the game's speed is right up to (creation_policy::kPhysicsFps), 0 in any other engine; and
// the mod that sees to its speed at any rate already, "" for none.
uint32_t SpeedFps() noexcept;
const char* SpeedMod() noexcept;
// The resolution control was found.
bool Found() noexcept;
// The part of the screen's width and height to render, or 0 for all of it. Takes effect with the engine's next frame.
// Once it was used the engine is held at the full size, not let go: it would keep the last size and grow back in small
// steps, only while the camera moves.
void Want(float scale) noexcept;
// The camera offset of the frame being drawn, in clip units, for a screen of this size. False until it was found, and
// for values that are not of its cycle.
bool Offset(uint32_t width, uint32_t height, float& x, float& y) noexcept;
}
