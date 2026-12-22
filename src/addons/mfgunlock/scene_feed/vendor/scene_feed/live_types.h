#pragma once
// SceneFeed live: the data that moves between the observers, the composer and the generator seats.
//
// One chain is fed per process. Everything here lives on the device that presents: the game's own DirectX 12 device,
// or the bridge's DirectX 12 device when the game renders with DirectX 11 (live_bridge.h).
#include <Windows.h>
#include <d3d12.h>
#include <dxgiformat.h>
#include <cstdint>

namespace scene_feed::live
{
// What an observer hands over for one frame: copies it owns (never the game's own resources), on the presenting
// device. Each resource can be read as D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE once the commands the observer
// recorded or submitted for this frame have run (an observer copy rests in that state; a texture shared from
// DirectX 11 rests in COMMON, which promotes to it), and stays untouched until the observer's next capture.
struct CandidateCapture
{
    // A capture handed out for validation only. No retained handle or
    // previous-frame content is ever eligible here.
    ID3D12Resource* texture = nullptr;
    uint64_t key = 0;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool reversed = false;
    uint32_t left = 0, top = 0;
};

struct SceneCapture
{
    CandidateCapture otherDepth, otherVelocity;
    ID3D12Resource* beforeUi = nullptr; // candidate only, evaluated against the actual display image
    D3D12_RESOURCE_STATES beforeUiState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // The frame's main depth, values as the game wrote them.
    ID3D12Resource* depth = nullptr;
    DXGI_FORMAT depthRead = DXGI_FORMAT_UNKNOWN;   // what a shader view reads it with (live_policy::DepthReadFormat)
    uint32_t depthWidth = 0, depthHeight = 0;
    bool depthFresh = false;
    uint32_t depthLeft = 0, depthTop = 0;                       // written for this frame; false keeps the last copy (or none)
    bool reversedKnown = false, reversed = false;  // from the game's clear value (live_policy::DepthDirection)
    uint64_t depthKey = 0;                         // identity of the game's target; a change is worth a log line
    uint32_t depthDraws = 0;                       // draws that segment carried

    // The best velocity candidate, texels as the game wrote them (decoding is the composer's job).
    ID3D12Resource* velocity = nullptr;
    DXGI_FORMAT velocityFormat = DXGI_FORMAT_UNKNOWN;   // the game's render-target view format
    uint32_t velocityWidth = 0, velocityHeight = 0;
    bool velocityFresh = false;
    uint32_t velocityLeft = 0, velocityTop = 0;
    uint64_t velocityKey = 0;                      // identity of the game's target; a change restarts the audit
    uint32_t velocityDraws = 0;

    // Sub-pixel jitter (DLSS / DLAA, an observer's SetJitter): the offset the draws that wrote the captured depth
    // were rasterised with, in pixels of the depth target, +X right, +Y down. `jittered` false: none of them was
    // moved and the offset is (0, 0). `jitterMixed`: they were moved by more than one offset (lists recorded across
    // a change of the offset), so the frame has no single jitter and nothing temporal may use it.
    float jitterX = 0.0f, jitterY = 0.0f;
    bool jittered = false;
    bool jitterMixed = false;

    // The game's own temporal anti-aliasing left out this frame (an observer's SetGameEffects), and the camera offset
    // the game drew the frame with, in pixels of the scene as the game stores it (its sign as DLSS is told it is the
    // GameJitterFlipX/Y switches'). `gameJitterPeriod`: frames after which the offset repeats (0: none found).
    bool taaLeftOut = false;
    float gameJitterX = 0.0f, gameJitterY = 0.0f;
    uint32_t gameJitterPeriod = 0;
    // The game's anti-aliasing pass was found and ran on this frame (live11::Capture::taaKept): no DLSS on top of it.
    bool taaKept = false;
    // unrealup.1, DirectX 12: the pass as the game recorded it, kept or left out: the part of its picture the scene
    // fills, and its output. 0: none found.
    uint32_t taaWidth = 0, taaHeight = 0, taaOutputWidth = 0, taaOutputHeight = 0;
    // The game's own ClipToPrevClip for this frame, in FeedFrame::camera's form (ue4view.1: Unreal Engine's view
    // buffer, live11::Capture::camera). The composer's fill and the generator take it in place of the fit.
    // unityview.1: `gameCameraStored`: made from the camera at the scene's depth draws (live11::Capture::cameraStored;
    // gamecam.1: any engine, and live12's), its y running as the depth is stored; the feed turns it to the composer's
    // rows (live_policy::TurnCameraRows) where that depth is read mirrored, and drops it while [SceneFeed] CameraRead
    // is off or the camera disagrees with the game's own vectors (live_policy::CameraTrust).
    bool gameCameraKnown = false;
    float gameCamera[11]{};
    bool gameCameraStored = false;

    // For the periodic log line only.
    uint32_t depthTargets = 0;                     // scene-sized depth targets drawn to this frame
    uint32_t velocityCandidates = 0;               // scene-sized targets in a velocity format drawn to this frame

    // V1.8 game inputs (game_inputs/game_inputs.h): what the game handed its upscaler or frame generator, not what an
    // observer found. `gameInput` is the game_inputs::Runtime it came through (0: an observer's capture). Its depth and
    // velocity may be the game's own textures (read in the call's part, from the origin: they may be larger than it).
    // `gameScaleX/Y`: the vector scale the game declared (stored value x scale = pixels at the velocity's size).
    // `jitterDeclared`: gameJitterX/Y are the call's own jitter, told to DLSS as the call gives it.
    uint32_t gameInput = 0;
    float gameScaleX = 1.0f, gameScaleY = 1.0f;
    bool jitterDeclared = false;
    bool gameReset = false;                        // the call said the camera moved discontinuously
};

// The image a bridged DirectX 11 game presented, as a texture of the presenting device, for a presentation chain that
// is larger than the game's back buffer (live_bridge.h, DLSS upscaling). Readable as NON_PIXEL_SHADER_RESOURCE from
// `state` (COMMON: a texture shared from DirectX 11), and complete once the bridge waited for this present's fence.
struct SceneColor
{
    ID3D12Resource* texture = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    // Stored upside down against the presented image: a render texture of a Unity game on Direct3D (Unity draws into
    // render textures upside down there and turns the picture over when it copies one to the screen). The composer
    // then also writes its outputs the presented image's way up, for the generator (FeedFrame::screenDepth).
    bool upsideDown = false;
    // gameprofile.4: display values in a float format: the pass that reads the picture writes it to an 8-bit back buffer
    // without another tone curve. DLSS is not told it is HDR.
    bool display = false;
    // taatone.1: DLSS's image goes into its target out of sRGB: a float image of a game's that holds its 8-bit picture
    // that way (live11::ColourPass::decodedOutput). The picture itself is as stored.
    bool decodeOutput = false;
    // Active subrectangle inside a padded allocation. The composer and upscaler both consume this region.
    bool partial = false;
    uint32_t left = 0, top = 0;
    // optigaps.1: written on another queue than the feed's (the menu proxy's stretch on the game's queue under OptiScaler):
    // the feed's queue waits for `ready` to reach `readyValue` before it reads the picture or writes the chain's buffer.
    ID3D12Fence* ready = nullptr;
    uint64_t readyValue = 0;
};

// What the composer hands a seat for one frame. Both textures are the composer's, the same size, readable as
// NON_PIXEL_SHADER_RESOURCE once the frame's list has run, and untouched for the two frames after it.
struct FeedFrame
{
    ID3D12Resource* depth = nullptr;    // R32_FLOAT, the game's depth values (reversed or not, as captured)
    ID3D12Resource* motion = nullptr;   // R16G16_FLOAT: pixels at this size, current -> previous, +X right, +Y down
    // The same two with their rows mirrored (and the vectors' Y turned), when the image they were composed against is
    // stored upside down against the presented one (SceneColor::upsideDown): what a generator of the presented frames
    // reads. Null otherwise; then `depth` and `motion` lie as the presented image does.
    ID3D12Resource* screenDepth = nullptr;
    ID3D12Resource* screenMotion = nullptr;
    uint32_t width = 0, height = 0;
    bool sceneDepth = false;            // false: a flat far plane (no depth captured, or [SceneFeed] Depth=blank)
    bool sceneMotion = false;           // false: no vectors of the game's (zero, or the picture camera's)
    // The composer ran its picture camera on this frame (floor.1): the vectors are the camera's motion solved from
    // how the picture moved, zero where that did not hold.
    bool pictureMotion = false;
    // gameinputs.6: the picture camera ran on this frame and a fit of it (or the game's own camera) held lately, as
    // `cameraKnown` says before the feed's GeneratorCamera switch: DLSS may take these vectors (live_policy::DlssMotionFor).
    bool pictureFit = false;
    bool reversedKnown = false, reversed = false;
    // Set by the feed after the composer: the scene's sub-pixel jitter in pixels of this size (zero when the frame
    // was not jittered), and whether anything temporal should start again from this frame.
    float jitterX = 0.0f, jitterY = 0.0f;
    bool reset = false;
    // The camera's motion since the frame before, from the composer's camera-motion fill (the newest fit that held
    // and came back from the GPU, `cameraAge` frames before this one): with x, y this frame's clip-space position
    // (+X right, +Y up, the way `depth` and `motion` lie) and d the depth as captured, the frame before's is
    //   x' = (c0 x + c1 y + c2 d + c3) / w,  y' = (c4 x + c5 y + c6 d + c7) / w,  w = c8 x + c9 y + c10 d + 1.
    // A frame generator's ClipToPrevClip. False: no fit to tell (fill off, not running on, or too old); the feed
    // also clears it while [SceneFeed] GeneratorCamera=0.
    bool cameraKnown = false;
    float camera[11]{};
    uint32_t cameraAge = 0;
    // optiinput.6: whether the fill or the picture camera solved a camera on this frame, and why `cameraKnown` is false
    // ("" when it is true): "not_running" (no camera solved on this frame, or the one before where that is enough),
    // "no_fit" (none came back yet), "too_old" (the newest is older than the limit).
    bool cameraSolved = false;
    const char* cameraWhy = "";
    // The rest of the generator's camera (camfov.1, set by the feed from its switches): the vertical field of view
    // ([SceneFeed] GeneratorFov; below 0 the seat's estimate from the fits' turns, 0 the stand-in, above 0 radians),
    // and whether the seat adds the fits' steps up into a position and orientation ([SceneFeed] GeneratorPose).
    float generatorFov = -1.0f;
    bool generatorPose = true;
    // floor.1: `generatorFov` is the game's own (a Unity game's main camera, unity_screen.h), taken while the switch
    // asks for the estimate; the seat's status says "game".
    bool generatorFovGame = false;
    // V1.8 game inputs: a taken-over frame generation's HUD-less image and interface (with straight or premultiplied
    // alpha) for the DLSS-G seat, the game's own textures or the tap's copies, valid until the present and in the
    // D3D12_RESOURCE_STATES given. Null: none this frame.
    ID3D12Resource* hudless = nullptr;
    uint32_t hudlessState = 0;
    ID3D12Resource* ui = nullptr;
    uint32_t uiState = 0;
};
}
