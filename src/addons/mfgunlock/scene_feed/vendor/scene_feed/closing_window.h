#pragma once
// fromsoftres.7: the window of a FromSoftware game that is closing.
//
// Elden Ring lets go of its swap chain and then needs 8 to 14 seconds more to end its process (four clean exits, 24 Nov
// and 6 Dec 2026). The thread that does this owns the window too and answers no messages meanwhile, so the last frame
// stays on the screen and Windows calls the game "not responding" after 5 seconds; on 22 Dec it was closed as a hang
// 9 seconds in. Closed with Alt+F4 the engine hides its window itself (WM_CLOSE: ShowWindow(SW_HIDE), eldenring.exe
// 2.7.2.0 at 0x140E946FE); quit from its own menu it does not. So the chain's proxy hides it at the game's last release.
//
// A game that makes another chain for that window is not closing: it gets the window back first.
#include <Windows.h>
#include <atomic>

namespace scene_feed::closing_window
{
inline std::atomic<HWND> gHidden{nullptr};

// At the game's last release of its chain. Only a visible top-level window of the calling thread: another thread's
// window is changed through its messages, and that thread may be waiting for this one.
inline bool Hide(HWND window) noexcept
{
    if (!window || !IsWindow(window) || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return false;
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    if (!(style & WS_VISIBLE) || (style & WS_CHILD)) return false;
    gHidden.store(window, std::memory_order_release);
    ShowWindow(window, SW_HIDE);
    return true;
}

// Before a chain is created for `window`: true when Hide had hidden it.
inline bool ShowAgain(HWND window) noexcept
{
    HWND hidden = window;
    if (!window || !gHidden.compare_exchange_strong(hidden, nullptr, std::memory_order_acq_rel) || !IsWindow(window))
        return false;
    if (GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId()) ShowWindow(window, SW_SHOW);
    else ShowWindowAsync(window, SW_SHOW);
    return true;
}
}
