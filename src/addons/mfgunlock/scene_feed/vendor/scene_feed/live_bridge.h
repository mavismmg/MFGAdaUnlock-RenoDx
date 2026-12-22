#pragma once
// SceneFeed live, DirectX 11 bridge: gives a DirectX 11 game a DirectX 12 presentation chain, so a frame generator
// that only presents on DirectX 12 can serve it.
//
// The game receives a swap chain object of the bridge's. Behind it:
//   - a real DirectX 11 swap chain on a hidden window, made with the game's own description: its buffer 0 is the
//     back buffer the game renders to, so sRGB views, MSAA and every GetBuffer/ResizeBuffers rule behave as on a
//     real chain;
//   - a DirectX 12 device and queue on the same adapter (LUID), and the presentation chain on the game's window,
//     created through the menu's DXGI layer (live_host.h) so the chosen seat and the menu attach to it;
//   - at Present: the back buffer is copied (or resolved) into a texture shared with the DirectX 12 device, a shared
//     fence is signalled on the DirectX 11 context and waited for on the DirectX 12 queue, the image is copied to
//     the presentation chain's back buffer (stretched over it when that chain is larger, Request::outputAtWindow)
//     and that chain presents.
// The bridge's chain is always the outermost object the game holds, exposes only the interface versions it
// implements, and treats exclusive fullscreen as borderless.
#include "live_policy.h"
#include "live_types.h"
#include <d3d11.h>
#include <dxgi1_6.h>

namespace scene_feed::live11
{
struct ColourPass;   // live_d3d11.h
struct TaaPass;      // live_d3d11.h
}

namespace scene_feed::bridge
{
struct Request
{
    IDXGIFactory2* factory = nullptr;    // native; the factory the game's creation ran on, or one from the device's adapter
    ID3D11Device* device = nullptr;      // the game's device
    HWND window = nullptr;
    DXGI_SWAP_CHAIN_DESC1 desc{};        // as the game asked
    bool fullscreenGiven = false;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
    live_policy::Seat seat = live_policy::Seat::eNone;   // decided by the feed; eDlssg: device and queue through seat_dlssg
    // The presentation chain takes the size of the window's client area when that is at least as large as the game's
    // back buffer in both dimensions and larger in at least one; otherwise, and when false, it is the game's size as
    // before. The window is followed while the chain lives. Everything the game sees keeps the game's size.
    bool outputAtWindow = false;
    // A game whose back buffer is FP16 (scRGB, linear BT.709) is presented on an R10G10B10A2 chain in HDR10 (PQ,
    // BT.2020), its image converted on the way: DLSS-G generates no frames on FP16 and scRGB (DLSS-G Programming Guide,
    // 11.0; STAR WARS Jedi: Fallen Order with HDR on, 24 Nov). The game still sees its FP16 chain. False: FP16 is
    // presented as FP16, as before ([SceneFeed] Hdr10=0).
    bool hdr10 = true;
};

// True: *chain is the game's chain (one reference). False: nothing is left behind, `why` names the step, and the
// caller creates the game's chain natively. One bridge per process.
bool Create(const Request& request, IDXGISwapChain1** chain, const char*& why) noexcept;
bool Active() noexcept;

// The bridge's DirectX 12 side, for the feed (null while no bridge is active).
ID3D12Device* Device() noexcept;
ID3D12CommandQueue* Queue() noexcept;

// From the feed, inside the presentation chain's Present (so inside the bridge's own Present, on the game's
// presenting thread): this frame's capture as resources of the bridge's DirectX 12 device. The observer's shared
// textures are complete on that device once the fence of this present has been waited for, which the bridge did
// before it called the presentation chain's Present.
bool Capture(live::SceneCapture& out) noexcept;

// The game's image for the frame being presented, at the game's size, when the presentation chain is larger than the
// game's back buffer (so the caller can upscale it into the presentation back buffer). False when the two are the
// same size or no bridge is active. Valid inside the presentation chain's Present, like Capture.
bool Color(live::SceneColor& out) noexcept;

// gameprofile.4: the game's anti-aliasing passes that draw the screen themselves (live11::ColourPass::direct) and were
// filled in by DLSS, or stretched where it did not run, since the process started.
uint64_t DirectPasses() noexcept;

// One line for the feed's periodic log entry (sizes, formats, copy path, what the DirectX 11 observer saw).
void Describe(char* text, size_t count) noexcept;

// ---- The scene event (V1.8 alpha.4): DLSS on the scene alone, the interface at the window's size.
// A Unity game calls SceneEvent on its render thread when its main camera has finished the frame's scene and before
// it draws the interface (unity_screen.h). There, on the game's context:
//   - the colour target the camera finished in (live11::LastColourTarget) is copied into a texture both devices
//     see, the observer's copies of the frame's depth and vectors are finished (live11::CaptureFrame), the shared
//     fence is signalled, and the bridge queue waits for it;
//   - the feed's handler records the frame's composition and DLSS on the bridge queue, with that image as DLSS's
//     input and a second shared texture at the back buffer's size as where its output goes, and returns whether DLSS
//     ran (the handler's list has been submitted then);
//   - when it ran: the queue signals the shared fence and the game's context waits for that on the GPU. A camera that
//     finished in the back buffer gets DLSS's image copied over it. One that finished in a render texture (Unity's
//     HDR camera target: stored upside down, in its own format, copied to the game's screen after this event) has
//     DLSS's image read in its place, and the game's smaller screen texture, interface included, drawn at the back
//     buffer's size (live11::OpenRedirect) until the present.
// When DLSS did not run nothing of the game's frame is changed. Inside the scene event bridge::Capture answers as it
// does inside a present.
using SceneHandler = bool (*)(const live::SceneColor& scene, ID3D12Resource* target) noexcept;
void SetSceneHandler(SceneHandler handler) noexcept;
void SceneEvent() noexcept;
// One line for the feed's log: scene events seen, ones DLSS was shown from, and the last one's outcome; and of those
// that ran DLSS since the last call, the render thread's time in the event (cpu_ms= average/longest) and the feed's
// part of it (feed_ms=, composition and DLSS recorded and submitted).
void DescribeScene(char* text, size_t count) noexcept;
// The last scene event's outcome: "in_place" (DLSS's image copied over the back buffer), "upscaled" (live11's window
// opened), or why nothing was done ("dlss_not_run", "no_colour_target", ...).
const char* SceneWhy() noexcept;
// V1.8 game inputs: a XeSS call of the game's on DirectX 11 (live.cpp OnGameCall11), on the game's render thread, as
// the live chain's anti-aliasing event (alpha.29's, for Unreal's pass): its picture is the scene, its output where
// DLSS's image goes. True: DLSS's image is in the output (XeSS need not run).
bool GameUpscale(const live11::TaaPass& pass) noexcept;
// urpdirect.1: the draw with which Unity's Universal pipeline stretches its scaled camera image over a target of the back
// buffer's size, about to run on the game's render thread (live11::ScaleHandler). The scene event's work, with that image
// as the scene. True: `*read` is a view of DLSS's image, for that one draw to read in the camera image's place; the game's
// own shader and everything it draws afterwards stay. False: nothing changed. The chain's lock is taken here and the
// feed's inside it, as at a present: never call it with the feed's held.
bool ScaleEvent(const live11::ColourPass& pass, ID3D11ShaderResourceView** read) noexcept;
}
