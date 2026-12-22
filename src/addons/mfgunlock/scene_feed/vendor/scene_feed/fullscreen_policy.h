#pragma once
// xemfgseat.1: exclusive fullscreen emulated for a SceneFeed chain on the XeMFG host's takeover seat.
//
// XeFG's own swap chain interpolates only in a window: libxess_fg 1.3.1.78 reads its native chain's GetFullscreenState
// when generation is switched on (and refuses: "Interpolation is not supported in fullscreen mode"), and its proxy's
// SetFullscreenState(TRUE) switches generation off. Elden Ring asks for exclusive fullscreen for HDR. So on such a chain
// the menu's proxy answers the game's fullscreen calls itself: the game's window becomes a borderless window over the
// display it asked for, its chain stays windowed (flip model, which presents HDR10 through SetColorSpace1 on a display
// Windows runs in HDR), and the game is told it is in fullscreen (GetFullscreenState, and Windowed in GetDesc and
// GetFullscreenDesc). The display keeps its mode: a mode the game asks for (ResizeTarget) is not set.
//
// The DLSS-G seat keeps real exclusive fullscreen: Streamline presents there, and DLSS-G generates in it. fromsoftres.6:
// but for FromSoftware's CS engine (EmulateSeat). It takes a DLSS mode's resolution only in fullscreen, and handles the
// real one badly: Elden Ring asked for it again on every frame for ten seconds while Windows refused (0x887A0022, 22 Dec
// 2026), and leaving the game with Alt+Tab is likely to crash it. No tearing there: the window shows the newest frame.
//
// The chain also gets V-Sync Off while the player has not chosen (as SceneFeed's DLSS-G seat, vsyncdefault.1), and
// tearing (below): a borderless window shows frames past the display's refresh only so.
//
// The decisions here need no Windows headers, so tests/scene_feed/live_policy_tests.cpp checks them on the CPU.
#include <cstdint>

namespace scene_feed::fullscreen_policy
{
// Window style bits (winuser.h).
inline constexpr uint32_t kPopup = 0x80000000u, kChild = 0x40000000u, kMinimize = 0x20000000u, kMaximize = 0x01000000u,
    kCaption = 0x00C00000u, kSysMenu = 0x00080000u, kThickFrame = 0x00040000u, kMinimizeBox = 0x00020000u,
    kMaximizeBox = 0x00010000u;
inline constexpr uint32_t kExDlgModalFrame = 0x00000001u, kExWindowEdge = 0x00000100u, kExClientEdge = 0x00000200u,
    kExStaticEdge = 0x00020000u;

// Whether a chain gets the emulation: [SceneFeed] FullscreenEmulation, a chain SceneFeed gave the XeMFG seat, made by the
// XeMFG host (XeFG's chain).
constexpr bool Emulate(bool setting, bool xemfgSeat, bool hostChain) noexcept
{
    return setting && xemfgSeat && hostChain;
}

// fromsoftres.6: whether a chain on the DLSS-G seat gets it: the same setting, in a game on FromSoftware's CS engine.
constexpr bool EmulateSeat(bool setting, bool fromsoftEngine) noexcept { return setting && fromsoftEngine; }

// The chain a game asks to create in fullscreen (Windowed FALSE) is created windowed, and starts in emulated fullscreen.
struct Creation
{
    bool windowed = true;          // what the chain is created with
    bool startFullscreen = false;  // the game is in (emulated) fullscreen from its creation
};
constexpr Creation AtCreation(bool emulate, bool askedWindowed) noexcept
{
    if (!emulate) return {askedWindowed, false};
    return {true, !askedWindowed};
}

struct Style
{
    uint32_t style = 0, exStyle = 0;
};
constexpr bool operator==(const Style& a, const Style& b) noexcept { return a.style == b.style && a.exStyle == b.exStyle; }

// A borderless popup: no caption, frame, system menu or size boxes, not minimized or maximized; the rest (visible,
// clip bits, extended bits other than the edges) as the game had them.
constexpr Style Borderless(const Style& current) noexcept
{
    Style borderless;
    borderless.style = (current.style & ~(kCaption | kSysMenu | kThickFrame | kMinimizeBox | kMaximizeBox | kMinimize | kMaximize))
        | kPopup;
    borderless.exStyle = current.exStyle & ~(kExDlgModalFrame | kExWindowEdge | kExClientEdge | kExStaticEdge);
    return borderless;
}

// A child window is part of another window: it is not restyled or moved, and its chain's fullscreen calls go to DXGI.
constexpr bool Placeable(uint32_t style) noexcept { return !(style & kChild); }

struct Rect
{
    long left = 0, top = 0, right = 0, bottom = 0;   // as RECT's LONG
};
constexpr bool operator==(const Rect& a, const Rect& b) noexcept
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// What the window needs to be the display's borderless window: its style, its place, or nothing.
struct Placement
{
    bool restyle = false;
    bool move = false;
};
constexpr Placement Place(const Style& current, const Rect& window, const Rect& display) noexcept
{
    return {!(Borderless(current) == current), !(window == display)};
}

// What the game is told: in emulated fullscreen, fullscreen (Windowed FALSE); otherwise what the chain says.
constexpr bool ReportedWindowed(bool emulate, bool emulatedFullscreen, bool chainWindowed) noexcept
{
    return emulate ? !emulatedFullscreen : chainWindowed;
}

// Tearing. A windowed chain shows no more frames than the display's refresh unless it was created with
// DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING (kept on every resize: DXGI refuses a resize without it) and presents at interval 0
// with DXGI_PRESENT_ALLOW_TEARING (24 Nov 22:27, Elden Ring borderless: XeFG presented about 150 frames a second with
// V-Sync off, the display showed 120). So with the emulation, where the system supports tearing and the window is not
// a child (a chain that may go to real fullscreen never presents with the flag), the chain gets both.
inline constexpr uint32_t kChainAllowTearing = 0x800u;     // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
inline constexpr uint32_t kPresentTest = 0x1u;             // DXGI_PRESENT_TEST
inline constexpr uint32_t kPresentAllowTearing = 0x200u;   // DXGI_PRESENT_ALLOW_TEARING
constexpr bool Tearing(bool emulate, bool supported, uint32_t windowStyle) noexcept
{
    return emulate && supported && Placeable(windowStyle);
}
constexpr uint32_t ChainFlags(bool tearing, uint32_t flags) noexcept
{
    return tearing ? flags | kChainAllowTearing : flags;
}
// `interval`: the sync interval actually submitted (after the menu's V-Sync).
constexpr uint32_t PresentFlags(bool tearing, uint32_t interval, uint32_t flags) noexcept
{
    return tearing && interval == 0 && !(flags & kPresentTest) ? flags | kPresentAllowTearing : flags;
}
}
