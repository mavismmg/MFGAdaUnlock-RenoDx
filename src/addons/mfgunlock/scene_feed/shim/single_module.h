// SPDX-License-Identifier: MIT
#pragma once
// The scene feed's log and module helpers, on MFG Unlock's own (feed_host.cpp).
#include <Windows.h>
namespace single_module
{
HMODULE Self() noexcept;
// System32's copy of `basename`, never one beside the game.
HMODULE LoadSystemModule(const wchar_t* basename) noexcept;
void Log(const wchar_t* text) noexcept;
}
