// SPDX-License-Identifier: MIT
#pragma once
// 32-bit games: the panel is drawn by the helper, the keyboard and the mouse are the game's. What the game's window gets
// goes to the helper with each frame, and while the panel is open the game sees none of it.
#include "link.h"

#include <windows.h>

namespace scene_feed::game32::input
{
void Watch(HWND window) noexcept;                       // the window of a chain that was just made
uint32_t Take(Input (&events)[kInputs]) noexcept;       // what came since the last frame, oldest first
void Block(uint32_t bits) noexcept;                     // eMouse | eKeyboard | eWarp, the helper's answer; 0 without a helper
}
