// SPDX-License-Identifier: MIT
#pragma once
// The original's own menu patches import tables; MFG Unlock hooks the exports themselves.
#include <Windows.h>
namespace single_overlay::application_imports
{
inline bool Armed(HMODULE) noexcept { return true; }
}
