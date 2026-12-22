#pragma once
// SceneFeed (V1.8 ue3res.1): what the feed asks of an Unreal Engine 3 game: the resolution for the menu's DLSS mode
// (live_policy::PlanResolution), set the way UE3's own console command "SETRES WxH" sets it, live, with no restart and
// no file written (XCOM 2, 6 Dec: the menu could only say "Set the game's resolution to 1280x720").
//
// The route is read out of the game's executable once, on a worker thread (ue3_policy.h): the one function that loads
// the literal L"SETRES" (UGameViewportClient::Exec), GEngine from its first steps, and from its SETRES branch the
// client's Viewport and ViewportFrame members and the IsFullscreen and Resize vtable slots. At an ask the game viewport
// client is found among GEngine's members as the one whose viewport holds the game's window handle (the only such
// member, checked again before every ask). The main thread of the game's window (UE3's game thread pumps its messages)
// is asked through a WH_GETMESSAGE hook, as unity_screen.h asks Unity's: there the viewport's full-screen state is read
// and ViewportFrame->Resize(W, H, that state, -1, -1, -1) is called, as SETRES calls it.
//
// Only a game in full screen is asked (on the DirectX 11 bridge exclusive full screen is emulated, and the display keeps
// its mode): in a window, or UE3's borderless window, SETRES resizes the window instead. When the resize leaves the
// game's window smaller than its monitor, it is put back over the monitor (the bridge's emulated full screen covers it).
// Anything not found, ambiguous or changed leaves the game alone, with the reason.
#include <Windows.h>
#include <cstdint>

namespace scene_feed::ue3_screen
{
// The game's executable carries UE3's SETRES route. The first call starts the search on a worker thread; false until it
// is done and found.
bool Detect() noexcept;
// Whether the search found it, without starting it.
bool Detected() noexcept;

// The engine can be asked now: its game viewport client holds a viewport whose window is `window`, and the window covers
// its monitor. Found once and kept; looked for again (once a second at most) when the check fails. `why` when not.
bool Askable(HWND window, const char*& why) noexcept;

// Asks the main thread of `window` for `width` x `height`. False: not asked (LastWhy says why).
bool Ask(HWND window, uint32_t width, uint32_t height) noexcept;
// An ask is on its way to the main thread or running there; one never taken is given up after a few seconds.
bool Busy() noexcept;

// For the log and the menu: the last outcome's reason ("" when the last ask reached Resize).
const char* LastWhy() noexcept;
}
