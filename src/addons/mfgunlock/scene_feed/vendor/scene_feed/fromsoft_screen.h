#pragma once
// SceneFeed (V1.8, fromsoftres.1): FromSoftware's CS engine asked for a resolution the way its own options menu sets it,
// so a DLSS mode picked in the mod's menu changes what the game renders at, live, with no restart and no file written.
//
// The engine is known by its window object's class, CS::CSWindowImp (C++ RTTI in the game's executable), never by the
// executable's name. Its object is found once, as the pointer in the executable's data whose object starts with that
// class's vtable; the screen settings struct inside it by its values (fromsoft_policy.h FindScreenBlock), checked again
// before every ask. An ask writes the width and height of the active screen mode into the wanted struct; the engine
// applies it at its next update (validating it against the display's modes) and resizes its swap chain, which SceneFeed's
// DLSS-G seat then presents at the display's size (live_policy.h PlanOutput). fromsoftres.3: the engine's check takes
// only a size its list for the mode holds, so only a listed size is asked for (ListedSizes, live_policy.h
// ListedModeSize).
//
// Full screen and borderless only. Anything not found, ambiguous or changed leaves the game alone, with the reason.
#include <cstdint>

namespace scene_feed::fromsoft_screen
{
// The game's executable carries CS::CSWindowImp's RTTI (one look, kept for the process). No game memory is read.
bool Detect() noexcept;

// The engine can be asked now: its window object and screen settings were found (the active mode's resolution being the
// game's `gameWidth` x `gameHeight`, or the last size asked), in full screen or borderless. Found once and kept; looked at
// again (a few times a second at most) when the check fails. `why` when not.
bool Askable(uint32_t gameWidth, uint32_t gameHeight, const char*& why) noexcept;

// Asks for `width` x `height` in the active screen mode. True when written; `why` when not. fromsoftres.3: what the
// engine made of it is read back 0.1, 1 and 3 s later (at Askable) and logged: taken, put back, replaced or waiting.
bool Ask(uint32_t gameWidth, uint32_t gameHeight, uint32_t width, uint32_t height, const char*& why) noexcept;

// fromsoftres.3: the sizes the engine takes for the active screen mode (fromsoft_policy.h FindSizeLists), as width,
// height pairs in `pairs` (at most `capacity` sizes), read at the last Askable that found the engine. 0: not known (the
// lists were not found), and the DLSS mode's own size is asked as before.
uint32_t ListedSizes(uint32_t* pairs, uint32_t capacity) noexcept;

// fromsoftres.5: once the game renders at the size asked, the engine's settings hold the player's own resolution again,
// so that the engine saves that one. In full screen the engine goes back to it by itself when the game's window was left
// and taken again; true once after that (asked again then, and not counted as the game changing it).
bool TakeReturned() noexcept;

// fromsoftres.5: the engine asked for the player's own resolution again, when the game renders at a size asked here and no
// DLSS mode wants one any more. Nothing otherwise.
void GiveBack(uint32_t gameWidth, uint32_t gameHeight) noexcept;

// For the log and the menu: the last outcome's reason, the screen mode ("full_screen", "borderless", "window", "").
const char* LastWhy() noexcept;
const char* ModeName() noexcept;
}
