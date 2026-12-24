// SPDX-License-Identifier: MIT
#pragma once
// 32-bit games: the helper's process, and the presentation chain it stands behind (link.h).
#include <Windows.h>

namespace scene_feed::game32
{
// Starts the helper and has it prepare its device, without waiting. Once per process.
void Launch(const LUID& adapter) noexcept;
// It is prepared: chains can be made.
bool Ready() noexcept;
// It could not be started, or has gone: the game's chains stay its own.
bool Failed() noexcept;
}
