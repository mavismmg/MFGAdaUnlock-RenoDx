#pragma once
// SceneFeed live: what the feed asks of a Unity game: for the menu's DLSS mode (live_policy::PlanResolution), and
// for its main camera's motion vectors and lens (floor.1).
//
// Unity's scripting API runs on the game's main thread, which is the thread of its window. A message posted to the
// window is caught there by a WH_GETMESSAGE hook on that thread alone; the hook calls into the game's own scripting
// runtime (the C API Mono and IL2CPP export) and takes itself away again. The requests are:
//   - URP with a verified scene scaling path: keep Screen at output size and change just the current pipeline
//     asset's renderScale. In Mono, request URP's own motion pass and move eligible camera-space canvases
//     onto the native overlay until scaling stops. Camera flags and queued passes are distinct from the
//     texture that the D3D11 observer must independently find and validate.
//   - UnityEngine.Screen.SetResolution(width, height, the full-screen mode the game has now). In borderless (and on
//     the bridge, exclusive is borderless) Unity keeps its swap chain at the window's size, draws its whole frame,
//     interface included, into a texture of the smaller size and stretches that over the swap chain itself. It maps
//     the mouse to the smaller size on its own, so everything the game's scripts do with screen positions still fits;
//   - the scene event: a CommandBuffer at CameraEvent.AfterEverything on Camera.main whose one command is
//     IssuePluginEvent(SceneEvent). Unity calls SceneEvent on its render thread once the main camera has finished
//     the frame's scene and before the interface is drawn: there the feed runs DLSS on the scene alone and has the
//     interface drawn at the window's size (live_bridge.h SceneEvent, live_d3d11.h OpenRedirect).
//
//   - the main camera's motion vectors (floor.1, WantVectors): Camera.main.depthTextureMode gets
//     DepthTextureMode.MotionVectors added. Unity's built-in render pipeline then draws its motion-vector texture
//     every frame, the camera's own motion on every pixel and each moving object's over it, whether or not an effect
//     of the game's reads it; the feed's observer finds that texture as it finds any velocity target. The bit is
//     taken back from a camera that stopped being Camera.main and when the wish is withdrawn, and never from a camera
//     that had it set already. The camera's lens (its vertical field of view and clip planes) is read on the same
//     pass, for the frame generator's camera. A scriptable render pipeline decides for itself what it draws, and may
//     ignore the bit.
//
// Only a game in full screen (exclusive or borderless) is asked for a resolution: in a window, SetResolution would
// shrink the window. Nothing is held across the calls: Unity may wait for its render thread while it resizes, and
// that thread may be in the feed's Present or in SceneEvent.
#include <Windows.h>
#include <cstdint>

namespace scene_feed::unity_screen
{
enum class Runtime : uint32_t { eNone = 0, eMono = 1, eIl2cpp = 2 };
const char* RuntimeName(Runtime runtime) noexcept;
// The scripting runtime loaded in this process (Mono's module or IL2CPP's GameAssembly.dll), looked at again on
// every call. Whether it is Unity's shows when the call looks for UnityEngine.Screen.
Runtime Detect() noexcept;

struct UrpTarget
{
    uint32_t width = 0, height = 0; // native output, never the scaled camera
    float scale = 0;                // 0: URP's motion pass alone, the game's scale and Screen stay as they are
    bool nativeCanvas = true;
    // urpdirect.1, the DirectX 11 bridge: only a URP game is served through this target. A game on the built-in
    // pipeline keeps its Screen.SetResolution and scene event, and nothing of its camera choice changes.
    bool urpOnly = false;
    // indiefix.2: URP's own temporal anti-aliasing is off on the cameras drawn to the screen while DLSS runs.
    bool dropTaa = false;
    bool operator==(const UrpTarget&) const = default;
};
struct UrpStatus
{
    UrpTarget checked;
    bool identified = false;
    bool ready = false;           // both Screen and the active asset read back as requested
    bool owned = false;           // a scale we changed is still outstanding
    bool waiting = false;         // waiting for Screen.SetResolution to take effect
    int bridge = 0;               // managed URP request and canvas diagnostics; not proof of GPU output
    bool bridgeActive = false;    // reconcile even if renderScale was already the requested value
    int taaCameras = 0;           // cameras whose temporal anti-aliasing is left out (-1: it could not be)
    const char* why = "";
};
// Updates the desired state without calling Unity. True requests a main-thread pass even if the observed
// scene already has the requested dimensions. Ordinary camera/event passes also reconcile asset changes.
bool WantUrp(UrpTarget target) noexcept;
void ReleaseUrp(HWND window) noexcept;

// Asks the main thread of `window` for, in this order:
//   - width and height both non-zero: ask for that scene size (URP uses the native target above);
//   - event true: the scene event on Camera.main (moved there from the camera it was on, when Camera.main changed;
//     put on again when it was taken off); false: the scene event on no camera;
//   - the main camera's motion vectors as WantVectors last said, and its lens (as AskCamera asks for alone).
// False: not asked (no runtime, no window thread, an ask already on its way, or the hook was refused).
bool Ask(HWND window, uint32_t width, uint32_t height, bool event) noexcept;
// An ask is on its way: posted, and the main thread has not taken it yet or is still inside its pass. One it never
// takes is given up after a few seconds (Last().why = "no_message_loop"; an AskCamera's: Last().vectorsWhy).
bool Busy() noexcept;

// floor.1: whether the passes that follow add motion vectors to Camera.main (true) or take back what they added
// (false). Only a pass does anything: the feed asks again (AskCamera) when this changes, and every few seconds for
// the camera a new scene brought.
void WantVectors(bool wanted) noexcept;
// Asks the main thread of `window` to reconcile any pending URP scale and read the camera's motion vectors and
// lens. An attached fallback event follows camera changes. Last().vectorsWhy reports refusals.
// Shares Ask's one ask at a time (Busy).
bool AskCamera(HWND window) noexcept;

// What SceneEvent calls, on Unity's render thread. Set once by the feed; null: SceneEvent only counts.
using SceneDone = void (*)();
void SetSceneDone(SceneDone done) noexcept;
// Scene events Unity has called so far in this process.
uint64_t Events() noexcept;
// floor.2: cameras the scene event has been put on so far (a scene that loaded a new main camera adds one).
uint64_t SceneCameras() noexcept;

struct Outcome
{
    uint32_t asks = 0;                 // asks made
    uint32_t calls = 0;                // asks that reached SetResolution and returned
    uint32_t width = 0, height = 0;    // the size asked last (0: the last ask asked for none)
    int mode = -1;                     // UnityEngine.FullScreenMode it was asked with (0 exclusive, 1 borderless,
                                       // 2 maximised window, 3 window); -1 unknown
    int beforeWidth = -1, beforeHeight = -1;   // Screen.width and Screen.height before the call
    const char* why = "";              // "" when the last ask reached SetResolution (or asked for none); else a code
    bool event = false;                // the scene event is on a camera after the last ask
    bool scriptable = false;           // GraphicsSettings.currentRenderPipeline returned an asset
    bool builtin = false;              // verified null pipeline on the active OptiScaler scale path
    bool untaggedCamera = false;       // unique on-screen perspective camera when Camera.main is null
    bool windowed = false;             // a built-in scale request must wait for fullscreen
    UrpStatus urp;
    const char* eventWhy = "";         // the last ask's scene-event step: "attached", "detached", "no_main_camera"...
    // floor.1, the last pass's word on Camera.main.
    bool vectors = false;              // camera flag read back; only the observer can prove a texture was drawn
    const char* vectorsWhy = "";       // "set", "set_again", "already", "restored", "off", "no_main_camera", "no_getter",
                                       // "no_setter", "exception"...
    int depthTextureMode = -1;         // its DepthTextureMode flags after the pass (1 depth, 2 normals, 4 motion vectors)
    bool lensKnown = false;            // the four below were read
    float fovDegrees = 0.0f;           // Camera.fieldOfView: vertical, degrees
    float nearPlane = 0.0f, farPlane = 0.0f;
    bool orthographic = false;
};

// flat2d.6: how Camera.main projects, as the last pass that could read it found it: a 2D game's is orthographic. Kept
// while later passes find no main camera or end in a fault. Any thread.
enum class Projection : uint32_t { eUnknown = 0, ePerspective = 1, eOrthographic = 2 };
Projection MainCameraProjection() noexcept;
Outcome Last() noexcept;
}
