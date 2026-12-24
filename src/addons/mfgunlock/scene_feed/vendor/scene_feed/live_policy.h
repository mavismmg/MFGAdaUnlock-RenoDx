#pragma once
// SceneFeed live (V1.8): frame generation for games that hand over no depth or motion vectors of their own. The
// observers (observer_d3d11.cpp, observer_d3d12.cpp) watch how a game renders, the composer turns what they capture
// into one depth texture and one motion-vector texture, and a seat (XeMFG through xess/d3d12_host.h, or DLSS Frame
// Generation through a Streamline this mod starts itself, streamline_seat.h) presents with them.
//
// This header holds every decision that needs no graphics API, so tests/scene_feed/live_policy_tests.cpp checks them
// on the CPU: which generator a chain gets, which depth target is the scene's, when a target is copied, how a
// velocity texture's values become pixels, and when a decoding counts as proven.
//
// Nothing is trusted because it looks right. A format only makes a texture a candidate; a candidate's decoding is
// used once it predicts, better than "nothing moved", how the previous frame's pixels became this frame's.
#include "scene_feed/mip_bias_policy.h"
#include "scene_feed/shader_threads.h"
#include <dxgiformat.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <utility>

namespace scene_feed::live_policy
{
// ---------------------------------------------------------------- settings ([SceneFeed] in RTX40MFG-UI.ini)
enum class Generator : uint32_t { eAuto = 0, eDlssg = 1, eXemfg = 2 };
// eAuto: a proven velocity texture, else the camera's motion solved from the picture ([SceneFeed] PictureCamera; with
// that off, zero vectors, and the generator's own optical flow carries the motion).
// eZero: always zero vectors. eProven: only proven vectors, otherwise no generation.
enum class MotionMode : uint32_t { eAuto = 0, eZero = 1, eProven = 2 };
// eScene: the scene's depth target. eBlank: a cleared depth texture, for telling a seat problem from an observer
// problem in one run.
enum class DepthMode : uint32_t { eScene = 0, eBlank = 1 };
// Which way up the scene's depth is read. Some engines draw the scene upside down and turn the picture over at the
// end (Unity on Direct3D): eAuto finds out (DecideFlip), eOn and eOff say it, for telling a wrong verdict from
// another fault in one run.
enum class Flip : uint32_t { eAuto = 0, eOn = 1, eOff = 2 };
// The DLSS mode the menu picks for a game that has no DLSS setting of its own (PlanResolution). eGame: the game's
// own resolution decides (DLAA at its window's size, upscaling below it). The others line up with DlssQuality, so a mode
// and the quality DlssQualityFor names for its size are one value.
// gameprofile.6: eGame is no longer offered for the feed's own mode (ParseFeedDlssMode); it stays OptiDlssMode's Auto.
enum class DlssMode : uint32_t { eGame = 0, eDlaa = 1, eQuality = 2, eBalanced = 3, ePerformance = 4, eUltraPerformance = 5 };
inline constexpr uint32_t kDlssModes = 6;
// gameprofile.6: the feed's mode until one is picked. A game may be too heavy for DLAA.
inline constexpr DlssMode kDefaultDlssMode = DlssMode::ePerformance;
// layerview.1: what the feed hands the frame generator, drawn over the frame about to be presented ([SceneFeed]
// LayerView, scene_feed/layer_view.h): the depth, the motion vectors, the vectors checked against how the picture
// moved since the frame before, or all three beside the picture. The menu's order; the values are the menu's indices.
enum class LayerView : uint32_t { eOff = 0, eDepth = 1, eMotion = 2, eCheck = 3, eGrid = 4 };
inline constexpr uint32_t kLayerViews = 5;
// How the presented frame's values are encoded, which the layer view writes its colours in: as stored for an SDR
// chain, linear scRGB (1.0 is 80 nits) for an FP16 chain, PQ for an HDR10 chain.
enum class ViewEncoding : uint32_t { eSdr = 0, eScRgb = 1, eHdr10 = 2 };
// The layer view's opacity over the frame, in percent ([SceneFeed] LayerViewOpacity): its range, and its default.
inline constexpr uint32_t kLayerViewOpacityMin = 10, kLayerViewOpacityMax = 100;
// Where a vector the game wrote disagrees with the camera's fitted motion ([SceneFeed] CameraMotion, with the fill;
// compose::Inputs::cameraMotion). eGame: the game's vector stands. eAll: the camera's motion in its place, everywhere,
// for telling whether the game's vectors are what smears (a figure that really moves smears instead). eJudged: the
// camera's motion only where the picture of the frame before bears it out clearly better than the game's vector.
// eAuto (unityview.1, the default): eJudged on a frame whose camera is the game's own (Unity's, Unreal's, or the one a
// frame generator of the game's was handed), where its motion is exact; eGame where the camera is a fit
// (CameraMotionFor). Subnautica's plants carry vectors of their own without the camera's motion in them (6 Dec census).
enum class CameraMotion : uint32_t { eGame = 0, eAll = 1, eJudged = 2, eAuto = 3 };

// V1.8 game inputs: the identity a capture of the game's own upscaler or frame generation inputs carries, with the
// runtime (game_inputs::Runtime) in the low bits, so a change of runtime restarts the audit.
inline constexpr uint64_t kGameKey = 0x47414d4500000000ull;

struct Settings
{
    bool enabled = true;
    Generator generator = Generator::eAuto;
    MotionMode motion = MotionMode::eAuto;
    DepthMode depth = DepthMode::eScene;
    bool bridgeD3D11 = true;      // take DirectX 11 swap chains through the DirectX 12 bridge
    bool bridgeVulkan = true;     // V1.8.1: and Vulkan ones
    bool observeVulkan = true;    // V1.8.1: their depth and vectors, where no upscaler call hands them over
    bool takeD3D12 = true;        // attach to DirectX 12 games that show no inputs of their own
    bool force = false;           // feed even when the game ships an upscaler or frame generation of its own
    bool optiUpscaleOnly = false; // explicit per-game request, read before swap chain creation
    bool trace = true;            // a status line in the log every few seconds (test builds)
    bool discovery = true;        // discovery.1: the game card and the SceneFeed report in the log (discovery.h)
    // DLSS Super Resolution / DLAA on the finished frame. These are read again while the game runs.
    bool dlss = true;             // run it where the seat's Streamline carries it
    // MFG Unlock 2.1.0: DLSS-G generates ([SceneFeed] FrameGeneration); false: DLSS or DLAA alone, on the DLSS-G seat
    // only (nothing else runs on XeMFG's). Read again while the game runs.
    bool frameGeneration = true;
    bool dlssAnyMotion = false;   // also on zero vectors (DlssMotion=any): smears in motion, for telling faults apart
    // On the picture camera's vectors (DlssMotionFor) in a game that draws none DLSS could use ([SceneFeed]
    // DlssCameraMotion; on, 0 to tell it apart).
    bool dlssCameraMotion = true;
    bool jitter = true;           // move the game's viewport by a sub-pixel offset each frame while DLSS runs
    bool jitterFlipX = false, jitterFlipY = false;   // the offset's sign as DLSS is told it, per axis
    // The game's own motion blur and temporal anti-aliasing (GameEffect), read again while the game runs. False: left
    // out of the picture (the blur always, the anti-aliasing while DLSS runs); true: kept as the game draws them.
    bool gameMotionBlur = false;  // [SceneFeed] GameMotionBlur
    bool gameTaa = false;         // [SceneFeed] GameTaa
    // The game's own camera offset as DLSS is told it (FindGameJitter), per axis; read again while the game runs.
    // False: the picture moved opposite to the offset as stored (Unity's way); true: the way it is stored.
    bool gameJitterFlipX = false, gameJitterFlipY = false;   // [SceneFeed] GameJitterFlipX / GameJitterFlipY
    // Where the game's velocity holds nothing, the camera's own motion fitted to the vectors it did write
    // (compose::Inputs::fill); read again while the game runs.
    bool cameraFill = true;       // [SceneFeed] CameraFill
    // With it, a light the camera carries keeps its zero (compose::Inputs::light); read again while the game runs.
    bool carriedLight = true;     // [SceneFeed] CarriedLight
    // The fill's fitted camera motion also goes to the frame generator as its ClipToPrevClip (FeedFrame::camera);
    // false: the generator is told the camera stood still, as before alpha.18. Read again while the game runs.
    bool generatorCamera = true;  // [SceneFeed] GeneratorCamera
    // Unreal Engine's view buffer read as the game writes it (ue4view.1, ReadUnrealView): this frame's exact camera
    // offset for DLSS, and the game's own ClipToPrevClip for the fill and the generator in place of the fit. False:
    // the offset from FindGameJitter and the fitted camera, as before. Read again while the game runs.
    bool unrealView = true;       // [SceneFeed] UnrealView
    // The game's camera read from the constant buffers its draws into the scene's depth bind (unityview.1: Unity's
    // UnityPerFrame; gamecam.1: any engine, DirectX 11 and 12, FindSceneCamera): the game's own ClipToPrevClip for the
    // fill and the generator in place of the fit (while it agrees with the game's own vectors, CameraTrust), and its
    // jitter for DLSS where the game's anti-aliasing pass tells none. False: the fitted camera, as before. Read again
    // while the game runs; unityview's key UnityView is read where CameraRead is not given.
    bool cameraRead = true;       // [SceneFeed] CameraRead
    // A DirectX 11 game's FP16 (scRGB) back buffer is presented as HDR10 on R10G10B10A2 for the DLSS-G seat (bridge
    // Request::hdr10); false: FP16 as FP16, on which DLSS-G generates nothing. Read when the chain is made.
    bool hdr10 = true;            // [SceneFeed] Hdr10
    // xemfgseat.1: a DirectX 12 game's chain on the XeMFG host's takeover seat gets exclusive fullscreen emulated
    // (scene_feed/fullscreen_policy.h): XeFG's own swap chain interpolates only in a window. Read when the chain is made.
    bool emulateFullscreen = true;   // [SceneFeed] FullscreenEmulation
    // d3d12dlss.1: a DirectX 12 game in fullscreen set below its display's size presents at the display's size, DLSS
    // upscaling its frame (PlanOutput). Read when the chain is made.
    bool scaleOutput = true;         // [SceneFeed] ScaleOutput
    // With the fill, where the game's vector disagrees with the camera's motion (CameraMotion above); read again while
    // the game runs.
    CameraMotion cameraMotion = CameraMotion::eAuto;   // [SceneFeed] CameraMotion=auto|game|all|judged
    // The generator's camera besides ClipToPrevClip (camfov.1), read again while the game runs: its vertical field of
    // view (ParseGeneratorFov: below 0 estimated from the fits' turns, 0 the stand-in, above 0 radians), and a
    // position and orientation added up from the fits' steps (false: standing at the origin, as before).
    float generatorFov = -1.0f;   // [SceneFeed] GeneratorFov=auto|standin|<degrees>
    bool generatorPose = true;    // [SceneFeed] GeneratorPose
    // floor.1, all three read again while the game runs.
    // A game whose scene depth is not found is fed all the same: a flat far plane for depth (Decide's ePictureOnly).
    // False: nothing is generated until a depth is found, as before.
    bool pictureOnly = true;      // [SceneFeed] PictureOnly
    // Without proven vectors of the game's, the camera's motion is solved from how the picture moved since the frame
    // before, with the scene's depth where there is one (MotionSource::ePicture, compose's picture camera). False:
    // zero vectors, as before.
    bool pictureCamera = true;    // [SceneFeed] PictureCamera
    // flat2d.1, for 2D games, all three read again while the game runs.
    // Without the scene's depth, each part of the picture gets the motion that fits it best of several measured from the
    // picture: the camera's, or one of the game's layers' (compose::Inputs::layers). False: the camera's everywhere, and
    // in a 2D game (DepthContents) none at all. Off since flat2d.4: with it Vampire Survivors' grass shimmered in the
    // generated frames, which DLSS-G working on the picture alone kept clean (22 Dec).
    bool pictureLayers = false;   // [SceneFeed] PictureLayers
    // A depth target that holds one value everywhere, frame after frame, is taken as not found (DepthContents). False:
    // it is the scene's depth, as before.
    bool depthContents = true;    // [SceneFeed] DepthContents
    // Of what a game draws over its finished scene, only what stands still on the screen is kept apart as its interface
    // (layers::Detector::Pair::standing). False: all of it, as before. Off until a game that uses it has been played with it:
    // it reaches 3D games too, whose interface it keeps apart half a second later.
    bool interfaceStands = false; // [SceneFeed] InterfaceStands
    // A Unity game's main camera is asked to draw its motion vectors (unity_screen.h), so the game has a velocity
    // texture whatever its own effects need, and its lens is read for the generator. False: neither.
    bool unityVectors = true;     // [SceneFeed] UnityVectors
    bool unityNativeCanvas = true; // [SceneFeed] UnityNativeCanvas, read at startup
    // Diagnostics, off unless asked for, read again while the game runs: the feed takes the scene's depth, or the
    // game's velocity texture, as not found, so one run in any game shows what a game without one gets.
    bool ignoreDepth = false;     // [SceneFeed] IgnoreDepth
    bool ignoreVelocity = false;  // [SceneFeed] IgnoreVelocity
    Flip flip = Flip::eAuto;     // read again while the game runs, like the four above
    DlssMode dlssMode = kDefaultDlssMode;  // [SceneFeed] DlssMode, read again while the game runs (the menu writes it)
    bool gameSpeed = true;        // [SceneFeed] GameSpeed: a game whose physics follow its frame rate is held at theirs
    DlssMode namedDlssMode = DlssMode::eGame; // the mode the file names there; eGame: none, or "game"
    DlssMode optiDlssMode = DlssMode::eGame; // [SceneFeed] OptiDlssMode, eGame = Auto (OptiScaler's ratio)
    // V1.8 game inputs (game_inputs/game_inputs.h). Read once: the game's own FSR, XeSS and DLSS Super Resolution calls
    // are read for the generator (and a game that ships them is fed at all; one that ships DLSS-G still is not), and its
    // FSR or XeSS frame generation is taken over for the DLSS-G seat.
    bool gameInputs = true;       // [SceneFeed] GameInputs
    bool gameFgTakeover = true;   // [SceneFeed] GameFgTakeover
    // Read again while the game runs: DLSS in place of the game's FSR or XeSS upscaler (with Dlss on); the camera a
    // frame generator was handed (XeFG's matrices, FSR's camera information) for the generator in place of the fit;
    // which way up the textures of a call are against the presented image (auto: upside down where a Unity runtime is
    // loaded, Unity's way on Direct3D).
    bool gameDlss = true;         // [SceneFeed] GameDlss
    bool gameCamera = true;       // [SceneFeed] GameInputCamera
    Flip gameUpsideDown = Flip::eAuto;   // [SceneFeed] GameInputUpsideDown=auto|on|off
    // layerview.1, read again while the game runs (the menu writes the first two): the layer view, its opacity over the
    // frame (the grid is always opaque), and whether the DLSS-G seat gets the frame from before the view as its HUD-less
    // image, so the view (and the menu over it) stands still in generated frames rather than being warped by the
    // scene's vectors. False: the view is generated like the rest of the frame (an A/B for the HUD-less handling).
    LayerView layerView = LayerView::eOff;        // [SceneFeed] LayerView=off|depth|motion|check|grid
    uint32_t layerViewOpacity = kLayerViewOpacityMax;   // [SceneFeed] LayerViewOpacity=10..100
    bool layerViewHudless = true;                 // [SceneFeed] LayerViewHudless
    // mipbias.1, read again while the game runs (the menu writes it): the texture mip bias while the feed's own DLSS
    // upscales (mip_bias_policy.h).
    mip_bias::Setting mipBias;                    // [SceneFeed] MipBias=auto|sharp|off|<-3..0>
};

inline Generator ParseGenerator(const wchar_t* text) noexcept
{
    if (!text) return Generator::eAuto;
    if (!_wcsicmp(text, L"dlssg") || !_wcsicmp(text, L"dlss-g") || !_wcsicmp(text, L"dlss")) return Generator::eDlssg;
    if (!_wcsicmp(text, L"xemfg") || !_wcsicmp(text, L"xefg") || !_wcsicmp(text, L"xess")) return Generator::eXemfg;
    return Generator::eAuto;
}
inline DlssMode ParseDlssMode(const wchar_t* text) noexcept
{
    if (!text) return DlssMode::eGame;
    if (!_wcsicmp(text, L"dlaa")) return DlssMode::eDlaa;
    if (!_wcsicmp(text, L"quality")) return DlssMode::eQuality;
    if (!_wcsicmp(text, L"balanced")) return DlssMode::eBalanced;
    if (!_wcsicmp(text, L"performance")) return DlssMode::ePerformance;
    if (!_wcsicmp(text, L"ultra_performance") || !_wcsicmp(text, L"ultraperformance")) return DlssMode::eUltraPerformance;
    return DlssMode::eGame;
}
// gameprofile.6: [SceneFeed] DlssMode. "game", which older versions wrote for Game's resolution, reads as DLAA, which is
// the full size too: with it DLSS never took the place of the game's anti-aliasing, so a game with one ran without DLSS
// (Fallout 4, 22 Dec 2026). No mode, or none known: the default. The DLSS switch is what turns DLSS off.
inline DlssMode ParseFeedDlssMode(const wchar_t* text) noexcept
{
    if (text && !_wcsicmp(text, L"game")) return DlssMode::eDlaa;
    const DlssMode mode = ParseDlssMode(text);
    return mode == DlssMode::eGame ? kDefaultDlssMode : mode;
}
// What the settings file and the log call a mode (ParseDlssMode reads it back).
inline const wchar_t* DlssModeKey(DlssMode mode) noexcept
{
    switch (mode) {
    case DlssMode::eDlaa: return L"dlaa";
    case DlssMode::eQuality: return L"quality";
    case DlssMode::eBalanced: return L"balanced";
    case DlssMode::ePerformance: return L"performance";
    case DlssMode::eUltraPerformance: return L"ultra_performance";
    default: return L"game";
    }
}
// layerview.1: [SceneFeed] LayerView as the settings file says it; anything else is off.
inline LayerView ParseLayerView(const wchar_t* text) noexcept
{
    if (!text) return LayerView::eOff;
    if (!_wcsicmp(text, L"depth")) return LayerView::eDepth;
    if (!_wcsicmp(text, L"motion") || !_wcsicmp(text, L"vectors")) return LayerView::eMotion;
    if (!_wcsicmp(text, L"check")) return LayerView::eCheck;
    if (!_wcsicmp(text, L"grid") || !_wcsicmp(text, L"all")) return LayerView::eGrid;
    return LayerView::eOff;
}
// What the settings file calls a layer view (ParseLayerView reads it back); the log says it too.
inline const wchar_t* LayerViewKey(LayerView view) noexcept
{
    switch (view) {
    case LayerView::eDepth: return L"depth";
    case LayerView::eMotion: return L"motion";
    case LayerView::eCheck: return L"check";
    case LayerView::eGrid: return L"grid";
    default: return L"off";
    }
}
// A menu index (or anything else read back) as a layer view: past the last one is off.
inline LayerView LayerViewOf(uint32_t index) noexcept
{
    return index < kLayerViews ? LayerView(index) : LayerView::eOff;
}
// [SceneFeed] LayerViewOpacity, in percent, kept in its range (a missing or unreadable value is the default).
inline uint32_t LayerViewOpacity(int percent) noexcept
{
    if (percent <= 0) return kLayerViewOpacityMax;
    return std::clamp(uint32_t(percent), kLayerViewOpacityMin, kLayerViewOpacityMax);
}
// How the presented frame stores its values: an FP16 chain is linear scRGB (DXGI presents FP16 only that way), a
// 10-bit chain is PQ where its colour space was set to HDR10 (`hdr10Space`, from SetColorSpace1 on the chain) and SDR
// otherwise, and an 8-bit chain is SDR. Typeless formats count as their typed ones.
inline ViewEncoding ViewEncodingFor(DXGI_FORMAT format, bool hdr10Space) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return ViewEncoding::eScRgb;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return hdr10Space ? ViewEncoding::eHdr10 : ViewEncoding::eSdr;
    default:
        return ViewEncoding::eSdr;
    }
}
inline const char* ViewEncodingName(ViewEncoding encoding) noexcept
{
    return encoding == ViewEncoding::eScRgb ? "scrgb" : encoding == ViewEncoding::eHdr10 ? "hdr10" : "sdr";
}
inline CameraMotion ParseCameraMotion(const wchar_t* text) noexcept
{
    if (!text) return CameraMotion::eAuto;
    if (!_wcsicmp(text, L"game")) return CameraMotion::eGame;
    if (!_wcsicmp(text, L"all") || !_wcsicmp(text, L"camera")) return CameraMotion::eAll;
    if (!_wcsicmp(text, L"judged")) return CameraMotion::eJudged;
    return CameraMotion::eAuto;
}
// What the settings file and the log call it (ParseCameraMotion reads it back).
inline const char* CameraMotionName(CameraMotion mode) noexcept
{
    return mode == CameraMotion::eAll ? "all" : mode == CameraMotion::eJudged ? "judged"
        : mode == CameraMotion::eGame ? "game" : "auto";
}
// The mode a frame is composed with: eAuto settled by whether the frame's camera is the game's own (`gameCamera`).
inline CameraMotion CameraMotionFor(CameraMotion mode, bool gameCamera) noexcept
{
    if (mode != CameraMotion::eAuto) return mode;
    return gameCamera ? CameraMotion::eJudged : CameraMotion::eGame;
}
inline MotionMode ParseMotion(const wchar_t* text) noexcept
{
    if (!text) return MotionMode::eAuto;
    if (!_wcsicmp(text, L"zero")) return MotionMode::eZero;
    if (!_wcsicmp(text, L"proven")) return MotionMode::eProven;
    return MotionMode::eAuto;
}
inline DepthMode ParseDepth(const wchar_t* text) noexcept
{
    return text && !_wcsicmp(text, L"blank") ? DepthMode::eBlank : DepthMode::eScene;
}
inline Flip ParseFlip(const wchar_t* text) noexcept
{
    if (!text) return Flip::eAuto;
    if (!_wcsicmp(text, L"on") || !_wcsicmp(text, L"1") || !_wcsicmp(text, L"flipped")) return Flip::eOn;
    if (!_wcsicmp(text, L"off") || !_wcsicmp(text, L"0") || !_wcsicmp(text, L"upright")) return Flip::eOff;
    return Flip::eAuto;
}
inline const char* FlipName(Flip flip) noexcept
{
    return flip == Flip::eOn ? "on" : flip == Flip::eOff ? "off" : "auto";
}

// ---------------------------------------------------------------- seats
// eOptiScaler: OptiScaler's own frame generation, fed through its FG input (live_opti.h); never chosen by ChooseSeat.
enum class Seat : uint32_t { eNone = 0, eXemfg = 1, eDlssg = 2, eOptiScaler = 3 };
inline const char* SeatName(Seat seat) noexcept
{
    switch (seat) {
    case Seat::eXemfg: return "xemfg";
    case Seat::eDlssg: return "dlssg";
    case Seat::eOptiScaler: return "optiscaler";
    default: return "none";
    }
}

// Module paths and StreamlinePath are absolute, with the trailing separator removed from the folder.
// An adjacent folder with the same prefix or a plug-in below the folder belongs to the game until proven otherwise.
inline bool DirectlyIn(const wchar_t* path, const wchar_t* folder) noexcept
{
    if (!path || !folder || !*folder) return false;
    const size_t n = wcslen(folder);
    return !_wcsnicmp(path, folder, n) && path[n] == L'\\' && path[n + 1] && !wcspbrk(path + n + 1, L"\\/");
}

// Only the selected folder's own Streamline files are private. Never hide a game's executable folder or any
// of its ancestors, and keep scanning subdirectories and non-Streamline runtimes in that folder.
inline bool PrivateRuntimeFile(const wchar_t* folder, const wchar_t* selected, const wchar_t* executable,
    const wchar_t* file) noexcept
{
    if (!folder || !selected || !*selected || !executable || !*executable || !file || _wcsicmp(folder, selected)) return false;
    const size_t n = wcslen(selected);
    if (!_wcsnicmp(executable, selected, n) && executable[n] == L'\\') return false;
    return !_wcsicmp(file, L"sl.interposer.dll") || !_wcsicmp(file, L"sl.dlss_g.dll") || !_wcsicmp(file, L"nvngx_dlssg.dll")
        || !_wcsicmp(file, L"nvngx_dlss.dll");
}

// startnote.1: what the menu says of a DLSS-G start that failed although the seat found its files, instead of asking
// for them. `files`: what they lack (seat_dlssg::Available); `start`: the step that failed (seat_dlssg::Status::why),
// "" before a start. eDriver: the driver is too old to start DLSS-G without a model in the folder.
enum class StartNote : uint8_t { eNone, eDriver, eFailed };
inline StartNote StartNoteFor(const char* files, const char* start) noexcept
{
    if (!start || !*start || (files && !std::strncmp(files, "missing_", 8))) return StartNote::eNone;
    return std::strncmp(start, "driver_needs_model", 18) ? StartNote::eFailed : StartNote::eDriver;
}

// The paired route. `pluginRoute`: OptiScaler loaded the mod as its plugin and handed it the plugin API;
// `registered`: the API took the FG input kind (RegisterProvider); `selected`: [FrameGen] FGInput=Plugin and
// CustomFGInput empty, auto or the mod's name. Returns the refusal, or "" when the feed may run.
inline const char* OptiScalerRefusal(bool pluginRoute, bool registered, bool selected) noexcept
{
    if (!pluginRoute) return "optiscaler";
    if (!registered) return "optiscaler_no_fg_input";
    if (!selected) return "optiscaler_input_not_selected";
    return "";
}

// Upstream has no per-present callback for an input plugin. Only take a game's own
// chain on request, with the host configured for ordinary, non-generated presents.
inline bool PlainOptiPresentation(const wchar_t* input, const wchar_t* output) noexcept
{
    const auto off = [](const wchar_t* value) {
        return value && (!*value || !_wcsicmp(value, L"auto") || !_wcsicmp(value, L"NoFG") || !_wcsicmp(value, L"None"));
    };
    return off(input) && off(output);
}

struct OptiRoute { bool independent = false; const char* refusal = ""; };
inline OptiRoute ChooseOptiRoute(bool plugin, bool initialized, bool registered, bool selected,
    bool requested, bool plain, bool exports) noexcept
{
    if (!plugin || !initialized) return {false, "optiscaler"};
    if (registered && selected) return {}; // The paired input owns presentation, even with FG output None.
    if (!requested) return {false, OptiScalerRefusal(true, registered, selected)};
    if (!plain) return {false, "optiscaler_fg_conflict"};
    if (!exports) return {false, "optiscaler_ngx_unavailable"};
    return {true, ""};
}

// A menu or an early device can ask before InitializeASI/OptiPluginInit
// finishes. Only these two provisional refusals can become a plugin route.
// Never promote an accepted standalone route or retry a policy refusal.
inline bool PendingOptiRegistration(const char* refusal) noexcept
{
    return refusal && (!std::strcmp(refusal, "optiscaler") || !std::strcmp(refusal, "optiscaler_no_fg_input"));
}

// optiinput.5: on OptiScaler's route the fill's fits come back from its queue about 7 frames after they were recorded
// (The Forest at 72 fps, XeFG output: 4 readback slots served every other frame), past the 4 the feed's own seats allow,
// so no fitted camera ever reached OptiScaler (`camera fitted=0`). The newest fit that held goes to the generator up to
// this many frames old there; the status line says how old the ones handed over were.
constexpr uint32_t kOptiCameraFitFrames = 10;

// The OptiScaler FG input turns generation on after this many presents in a row had the feed's inputs, and off for
// any present without them (as the DLSS-G seat does).
constexpr uint32_t kOptiFramesBeforeOn = 8;
struct OptiGenerate
{
    uint32_t run = 0;
    // One present: whether it had inputs to generate from. Returns whether OptiScaler is asked to generate.
    bool Update(bool inputs) noexcept
    {
        if (!inputs) { run = 0; return false; }
        if (run < kOptiFramesBeforeOn) ++run;
        return run >= kOptiFramesBeforeOn;
    }
};

struct SeatInputs
{
    Generator wanted = Generator::eAuto;
    bool dlssgReady = false;      // the private Streamline started and reports DLSS-G supported on the adapter
    bool xemfgReady = false;      // the player's XeSS pair is installed where the XeFG host loads it
    // xemfgseat.1: XeMFG asked for by the menu's switch (not named in the settings file), and XeFG can be the DLSS-G
    // seat's own generator behind the private Streamline (xess/streamline_provider.h, the genswap route).
    bool xemfgBehindDlssg = false;
};
struct SeatChoice
{
    Seat seat = Seat::eNone;
    const char* why = "";
};
// DLSS-G where it can run, XeMFG everywhere else. A named generator that can't run gives way to the other, and the
// reason says so: a test build should still generate.
// xemfgseat.1: XeMFG wanted where XeFG can run behind the DLSS-G seat's Streamline takes the DLSS-G seat, with XeFG as
// its generator. Streamline keeps the swap chain (exclusive fullscreen and HDR as the game asks; XeFG's own swap chain
// interpolates only in a window), and the menu's switch then changes the generator live without moving the chain.
inline SeatChoice ChooseSeat(const SeatInputs& in) noexcept
{
    if (in.wanted == Generator::eXemfg && in.dlssgReady && in.xemfgBehindDlssg)
        return {Seat::eDlssg, "xemfg_behind_streamline"};
    if (in.wanted != Generator::eXemfg && in.dlssgReady) return {Seat::eDlssg, "dlssg"};
    if (in.wanted == Generator::eXemfg && in.xemfgReady) return {Seat::eXemfg, "xemfg"};
    if (in.xemfgReady) return {Seat::eXemfg, in.wanted == Generator::eDlssg ? "dlssg_unavailable" : "dlssg_unavailable_auto"};
    if (in.dlssgReady) return {Seat::eDlssg, "xemfg_unavailable"};
    return {Seat::eNone, "no_generator"};
}

// ---------------------------------------------------------------- formats
// The typeless family of a depth-stencil texture, as its resource or its view names it.
inline bool DepthFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
        return true;
    default:
        return false;
    }
}
// The format a texture of ours must have to take a copy of a depth target (CopyResource wants one family), and the
// format a shader reads its depth plane through. DXGI_FORMAT_UNKNOWN for anything that is no depth format.
inline DXGI_FORMAT DepthCopyFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
// dlss11input.1: a depth a game keeps in a colour texture for its upscaler, as the depth format it is copied and read as.
inline DXGI_FORMAT HandedDepthFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_TYPELESS;
    default: return format;
    }
}
inline DXGI_FORMAT DepthReadFormat(DXGI_FORMAT format) noexcept
{
    switch (DepthCopyFormat(format)) {
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// How likely a render target of this view format holds screen-space velocity: 0 is "not a candidate". Four-channel
// float targets are left out on purpose: that is every game's scene colour.
inline uint32_t VelocityRank(DXGI_FORMAT viewFormat) noexcept
{
    switch (viewFormat) {
    case DXGI_FORMAT_R16G16_FLOAT: return 6;
    case DXGI_FORMAT_R16G16_UNORM: return 6;
    case DXGI_FORMAT_R16G16_SNORM: return 5;
    case DXGI_FORMAT_R32G32_FLOAT: return 4;
    case DXGI_FORMAT_R16G16B16A16_UNORM: return 3;   // Unreal 4.26 and later keep depth beside the vector
    case DXGI_FORMAT_R16G16B16A16_SNORM: return 3;   // MFG Unlock 2.0.0: RE Engine (Resident Evil 4)
    case DXGI_FORMAT_R8G8_UNORM: return 2;
    case DXGI_FORMAT_R8G8_SNORM: return 2;
    default: return 0;
    }
}
// V1.8 game inputs: the typed format a velocity texture a game handed its upscaler is read through (a typeless one's
// float member), or UNKNOWN for a format no vector reading knows.
inline DXGI_FORMAT TypedVelocityFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM:
        return format;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}
inline bool UnormVelocity(DXGI_FORMAT viewFormat) noexcept
{
    return viewFormat == DXGI_FORMAT_R16G16_UNORM || viewFormat == DXGI_FORMAT_R16G16B16A16_UNORM || viewFormat == DXGI_FORMAT_R8G8_UNORM;
}

// A target the size of the scene: the output's shape (within 3 %), between a quarter and twice its size. Shadow maps,
// cube faces and atlases fail the shape; a render scale below the output passes.
inline bool SceneSized(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight) noexcept
{
    if (!width || !height || !outputWidth || !outputHeight) return false;
    const double shape = double(width) / double(height), wanted = double(outputWidth) / double(outputHeight);
    if (std::fabs(shape - wanted) > 0.03 * wanted) return false;
    const double scale = double(width) / double(outputWidth);
    return scale >= 0.25 && scale <= 2.0;
}

// The part of its targets the scene was drawn in (alpha.29). Unreal Engine 4 below 100 % screen percentage draws its
// scene into the top-left of targets of the full size (its view rectangle) and makes the whole image of it after its
// anti-aliasing. `left`, `top`, `width`, `height`: the viewport the scene's depth draws ran through. A part is one at
// the origin, smaller than the target both ways and of its shape (within two rows): a letterboxed or split view, a
// viewport at an offset, or one smaller than 64 pixels keeps the whole target.
// V1.8.1: Unreal Engine 5 makes its targets as large as the view, rounded up to whole blocks of pixels: at 67 % of
// 2560x1440 the view is 1716x965 and its targets are 1716x968. That is a part too, though not smaller both ways.
inline constexpr uint32_t kTargetRounding = 8;
struct SceneRegion
{
    uint32_t width = 0, height = 0;   // the target's size when `part` is false
    bool part = false;
    uint32_t x = 0, y = 0;
};
inline SceneRegion RegionOf(float left, float top, float width, float height, uint32_t targetWidth, uint32_t targetHeight,
    bool uniqueWindow = false) noexcept
{
    SceneRegion out;
    out.width = targetWidth;
    out.height = targetHeight;
    if (!targetWidth || !targetHeight || !(width > 0.0f && width <= float(targetWidth))
        || !(height > 0.0f && height <= float(targetHeight))
        || !(left >= -0.5f && left <= float(targetWidth)) || !(top >= -0.5f && top <= float(targetHeight))
        || (!uniqueWindow && (left > 0.5f || top > 0.5f)))
        return out;
    const long w = std::lround(width), h = std::lround(height);
    const bool rounded = uniqueWindow && long(targetWidth) - w < long(kTargetRounding) && long(targetHeight) - h < long(kTargetRounding)
        && (w != long(targetWidth) || h != long(targetHeight));
    if (w < 64 || h < 64 || (!rounded && (w >= long(targetWidth) || h >= long(targetHeight)))) return out;
    const double shaped = double(w) * double(targetHeight) / double(targetWidth);
    if (!rounded && std::fabs(shaped - double(h)) > 2.0) return out;
    const long x = left <= 0.5f ? 0 : std::lround(left);
    const long y = top <= 0.5f ? 0 : std::lround(top);
    if (x > long(targetWidth) - w || y > long(targetHeight) - h) return out;
    out.x = uint32_t(x);
    out.y = uint32_t(y);
    out.width = uint32_t(w);
    out.height = uint32_t(h);
    out.part = true;
    return out;
}

// Prefer the shader's declared group size. Preserve the older 8x8
// heuristic only when no shader metadata was observed.
inline bool CoversImage(uint32_t groupsX, uint32_t groupsY, uint32_t width, uint32_t height,
    shader_threads::Group threads = {}) noexcept
{
    if (!threads.Missing()) return threads.Covers(groupsX, groupsY, width, height);
    return groupsX && groupsY && width && height && uint64_t(groupsX) * 800u >= uint64_t(width) * 95u
        && uint64_t(groupsY) * 800u >= uint64_t(height) * 95u;
}

// ---------------------------------------------------------------- which depth target is the scene's
// A frame with fewer draws than this on its busiest scene-sized depth target is a menu, a video or a loading screen.
inline constexpr uint32_t kMinSceneDraws = 12;

// Evidence belongs to the draws in a single surviving attachment, not to the
// last viewport at Present. Zero denotes an unknown or multi-view draw.
struct WindowVotes
{
    struct Entry { uint64_t window = 0, draws = 0; };
    Entry entries[4]{};
    uint64_t total = 0;

    static uint64_t Pack(float left, float top, float width, float height) noexcept
    {
        if (!(left >= -0.5f && top >= -0.5f && width >= 64 && height >= 64
            && left <= 16384 && top <= 16384 && width <= 16384 && height <= 16384)) return 0;
        const auto pixel = [](float x) { return x <= 0.5f ? uint64_t(0) : uint64_t(x + 0.5f); };
        return pixel(left) | (pixel(top) << 16) | (pixel(width) << 32) | (pixel(height) << 48);
    }

    void Add(uint64_t window, uint32_t draws) noexcept
    {
        total += draws;
        if (!window || !draws) return;
        for (auto& e : entries) if (!e.window || e.window == window) {
            e.window = window;
            e.draws += draws;
            break;
        }
    }

    static bool Decode(uint64_t window, uint32_t width, uint32_t height, SceneRegion& out) noexcept
    {
        const auto pixel = [&](unsigned shift) { return float((window >> shift) & 0xffffu); };
        out = RegionOf(pixel(0),pixel(16),pixel(32),pixel(48),width,height,true);
        return out.part || (window && window == Pack(0,0,float(width),float(height)));
    }

    SceneRegion Resolve(uint32_t width, uint32_t height) const noexcept
    {
        for (const auto& e : entries) if (e.draws >= kMinSceneDraws && e.draws * 5 >= total * 4) {
            SceneRegion out{};
            if (Decode(e.window,width,height,out)) return out;
        }
        return {width,height};
    }
};
// A different target has to be the busiest for this many frames in a row before it replaces the scene's.
inline constexpr uint32_t kDepthSwitchFrames = 24;
// The scene's target going unused for this many frames lets the busiest one take over at once (the game recreated it).
inline constexpr uint32_t kDepthVanishFrames = 3;
// globalfix.1: the scene's target counts as unused when the scene left it for another: it took fewer draws than this
// and under half the busiest's. State of Decay 2 (UE4, D3D11) moves its scene between two depth targets of the
// window's size and keeps drawing a few things into the one it left; it waited the full kDepthSwitchFrames (or longer,
// a frame with no busiest broke the count) and DLSS lost its depth for 0.7 to 2.6 s each time.
inline constexpr uint32_t kDepthDesertedDraws = 24;

struct DepthUse
{
    uint64_t key = 0;        // the texture's identity, never dereferenced here
    uint32_t draws = 0;      // draws with depth writes possible while it was bound, this frame
};

// indiefix.2: a game that draws its scene into two targets in turns, a frame into the one and the next into the other
// (Grunn; three in turns are followed the same way). The picker holds on to one of them, rightly, since the other never
// is the busiest for long: every second frame then had no depth, and DLSS and the frame generator had it come and go.
// Which one the next frame draws into is known from the order they came in.
// depthturns.1: up to kMost of them. Unreal Engine 4 with screen-space global illumination on DirectX 11 takes four
// (Queen's Domain, GitHub 254): the picker met the right one every third frame, and DLSS, which starts on a run of good
// frames, never did.
class DepthTurns
{
public:
    static constexpr uint32_t kHistory = 12, kProof = 6, kMost = kHistory / 2;
    // The frame's uses, as the picker gets them, and the target the scene graph prefers (DepthPicker::Update). The next
    // frame's target; 0: no turns, or not sure of them yet.
    uint64_t Update(const DepthUse* uses, size_t count, uint64_t preferred = 0) noexcept
    {
        uint64_t busiest = 0;
        uint32_t draws = 0;
        for (size_t i = 0; i < count; ++i)
            if (uses[i].draws > draws) { draws = uses[i].draws; busiest = uses[i].key; }
        for (uint32_t i = kHistory - 1; i; --i) history_[i] = history_[i - 1];
        history_[0] = draws >= kMinSceneDraws ? busiest : 0;
        uint32_t period = 0;
        for (uint32_t turns = 2; turns <= kMost && !period; ++turns) if (Repeats(turns)) period = turns;
        // Each frame draws its scene into one of them and leaves the others alone. The target of a scene's depth pass and
        // the one its colours are drawn with are both drawn into in every frame, whichever is the busier. A few draws are
        // no scene (kDepthDesertedDraws): in GitHub 254 every frame draws once into the target of two frames before.
        const auto rests = [&](uint64_t key) {
            for (size_t i = 0; i < count; ++i)
                if (uses[i].key == key) return uses[i].draws < kDepthDesertedDraws && uses[i].draws * 2 < draws;
            return true;
        };
        bool alone = period != 0;
        for (uint32_t turn = 1; turn < period; ++turn) alone = alone && rests(history_[turn]);
        proof_ = alone ? (std::min)(proof_ + 1, kProof) : 0;
        turns_ = proof_ >= kProof ? period : 0;
        // What the scene graph found leads to the screen has the last word, as it has with the picker.
        if (preferred && preferred != busiest && !rests(preferred)) turns_ = 0;
        return turns_ ? history_[turns_ - 1] : 0;
    }
    // How many targets take turns (0: none do, or not sure of them yet).
    uint32_t Turns() const noexcept { return turns_; }

private:
    bool Repeats(uint32_t period) const noexcept
    {
        for (uint32_t i = 0; i < period; ++i) {
            if (!history_[i]) return false;
            for (uint32_t j = 0; j < i; ++j) if (history_[i] == history_[j]) return false;
        }
        for (uint32_t i = 0; i + period < kHistory; ++i) if (history_[i] != history_[i + period]) return false;
        return true;
    }
    uint64_t history_[kHistory]{};   // each frame's busiest target, the latest first
    uint32_t proof_ = 0, turns_ = 0;
};

class DepthPicker
{
public:
    uint64_t Main() const noexcept { return main_; }
    // The frame's uses of scene-sized depth targets. Returns the scene's target for the next frame (0: none).
    uint64_t Update(const DepthUse* uses, size_t count, uint64_t preferred = 0) noexcept
    {
        uint64_t best = 0;
        uint32_t bestDraws = 0, mainDraws = 0;
        for (size_t i = 0; i < count; ++i) {
            if (preferred && uses[i].key == preferred && uses[i].draws >= kMinSceneDraws) {
                if (main_ && main_ != preferred) ++switches_;
                main_ = preferred;
                challenger_ = 0;
                streak_ = unused_ = 0;
                return main_;
            }
            if (uses[i].key == main_) mainDraws = uses[i].draws;
            if (uses[i].draws > bestDraws) { bestDraws = uses[i].draws; best = uses[i].key; }
        }
        if (bestDraws < kMinSceneDraws) best = 0;
        if (!main_) {
            main_ = best;
            challenger_ = 0;
            streak_ = unused_ = 0;
            if (main_) ++switches_;
            return main_;
        }
        const bool deserted = best && best != main_ && mainDraws < kDepthDesertedDraws && mainDraws * 2 < bestDraws;
        unused_ = mainDraws && !deserted ? 0 : unused_ + 1;
        if (!best || best == main_) { challenger_ = 0; streak_ = 0; }
        else if (best == challenger_) ++streak_;
        else { challenger_ = best; streak_ = 1; }
        const bool vanished = unused_ >= kDepthVanishFrames && best && best != main_;
        if (vanished || streak_ >= kDepthSwitchFrames) {
            main_ = best;
            challenger_ = 0;
            streak_ = unused_ = 0;
            ++switches_;
        }
        return main_;
    }
    // The texture went away (its key may come back as another texture).
    void Forget(uint64_t key) noexcept
    {
        if (key == main_) { main_ = 0; unused_ = 0; }
        if (key == challenger_) { challenger_ = 0; streak_ = 0; }
    }
    uint32_t Switches() const noexcept { return switches_; }

private:
    uint64_t main_ = 0, challenger_ = 0;
    uint32_t streak_ = 0, unused_ = 0, switches_ = 0;
};

// Reversed depth from the value the game clears the scene's depth to: far is 0 when reversed. Unknown until a clear.
struct DepthDirection
{
    bool known = false, reversed = false;
    void Cleared(float value) noexcept
    {
        if (value <= 0.0f) { known = true; reversed = true; }
        else if (value >= 1.0f) { known = true; reversed = false; }
    }
};

// XeFG includes depth inversion in its context key. A missing texture says nothing about
// that key. A synthetic far plane can use either encoding, even for a picture-only menu.
// Keep its encoding on this stream, never the last sample, its camera or its validity.
struct GeneratorDepth
{
    struct Layout
    {
        uint32_t width, height;
        uint32_t left, top;
        DXGI_FORMAT format;
        bool upsideDown;
        bool operator==(const Layout&) const = default;
    };
    struct Step
    {
        DepthDirection blank{};  // applies to synthetic texels only
        bool bridge = false;     // preserve generation through a short gap
        bool hold = false;       // don't publish textures or flags to the host
        bool reset = false;
        uint32_t missed = 0;     // frames in a row without depth: so far, or on the frame it is back, how many it was away
    };
    static constexpr uint32_t kShortGap = 6;

    Step Update(uint64_t frame, const Layout& layout, bool cut, bool depth, DepthDirection sample) noexcept
    {
        Step step;
        if (!frame || !layout.width || !layout.height) {
            *this = {};
            step.hold = step.reset = true;
            return step;
        }
        if (cut || frame != last_ + 1 || layout != layout_) {
            step.reset = last_ != 0 || cut;
            *this = {};
        }
        last_ = frame;
        layout_ = layout;
        if (!depth) {
            pending_ = false;
            step.blank = encoding_;
            // Retire history after six missing frames. Changing the encoding on timeout
            // would itself recreate the context during a long picture-only menu.
            if (missing_ <= kShortGap) {
                ++missing_;
                if (encoding_.known && missing_ > kShortGap) step.reset = true;
            }
            step.bridge = encoding_.known && missing_ <= kShortGap;
            step.missed = missing_;
            return step;
        }
        const bool returning = missing_ && missing_ <= kShortGap;
        step.missed = missing_;
        missing_ = 0;
        if (!sample.known) {
            // A real texture cannot be reinterpreted using the blank plane's convention.
            pending_ = false;
            step.hold = encoding_.known;
            return step;
        }
        if (encoding_.known && sample.reversed != encoding_.reversed) {
            // One anomalous clear must not switch the context back and forth.
            if (!pending_) { pending_ = step.hold = true; return step; }
            step.reset = true;
        } else {
            step.bridge = returning && encoding_.known;
            if (!encoding_.known && sample.reversed) step.reset = true;
        }
        pending_ = false;
        encoding_ = sample;
        return step;
    }
private:
    Layout layout_{};
    uint64_t last_ = 0;
    uint32_t missing_ = 0;
    DepthDirection encoding_{};
    bool pending_ = false;
};

// ---------------------------------------------------------------- when a target is copied
// A target's content is complete at the end of the stretch of the frame with the most draws into it. A stretch
// ("segment") ends when the target is cleared or discarded, when the game stops rendering to it (colour targets), and
// at Present. The copy is taken at the end of the busiest segment: before the clear that would destroy it, or of the
// live target at Present. Engines clear, reuse and pool targets in every order, so nothing is assumed about which
// segment that is; a frame's busiest segment is learned from the frames before it.
//
// Greedy until learned: every segment that beats the frame's best so far is copied. Once frames agree, only a segment
// reaching most of the last frame's best is, which is one copy per frame in a steady scene.
class SegmentCapture
{
public:
    explicit SegmentCapture(uint32_t minDraws = 1) noexcept : minDraws_(minDraws ? minDraws : 1) {}

    void Draw(uint32_t count = 1) noexcept { draws_ += count; }
    uint32_t Pending() const noexcept { return draws_; }

    // The segment ends here (`last`: at Present). True: copy the target now, before anything else happens to it.
    bool EndSegment(bool last = false) noexcept
    {
        const uint32_t draws = draws_;
        draws_ = 0;
        largest_ = (std::max)(largest_, draws);
        if (draws < minDraws_ || draws <= frameBest_) return false;
        // The frame's last chance takes whatever is there when nothing was copied yet: a scene with fewer draws than
        // the last one (the camera turned to the sky) still has its depth.
        if (draws < threshold_ && !(last && !frameBest_)) {
            withheld_ = (std::max)(withheld_,draws);
            return false;
        }
        frameBest_ = draws;
        ++copies_;
        return true;
    }
    // A copy taken this frame holds the frame's busiest segment.
    bool Captured() const noexcept { return frameBest_ != 0; }
    uint32_t CapturedDraws() const noexcept { return frameBest_; }
    // The frame's longest stretch, taken or not (depthmiss.1: for the log of a frame that got none).
    uint32_t Largest() const noexcept { return largest_; }

    // After the frame's last EndSegment.
    void EndFrame() noexcept
    {
        // Alternating heavy and light frames can otherwise miss every light
        // frame forever when the game clears its depth before Present. Learn
        // only from a viable segment and let the lower bound expire on its own.
        const bool recovered = recovery_ && frameBest_ && frameBest_ < uint64_t(learned_) * 4 / 10;
        if ((!frameBest_ && withheld_) || recovered) {
            const auto draws = recovered ? frameBest_ : withheld_;
            ceiling_ = (std::max)(minDraws_,uint32_t(uint64_t(draws) * 4 / 5));
            recovery_ = 8;
        } else if (recovery_) --recovery_;
        withheld_ = 0;
        if (frameBest_) { learned_ = frameBest_; missed_ = 0; }
        else if (learned_) {
            // Nothing reached the threshold: the scene got lighter. Halve what is expected, and start over after a
            // few empty frames (a menu), so the next scene is learned greedily again.
            learned_ = ++missed_ >= 4 ? 0 : learned_ / 2;
        }
        threshold_ = uint32_t(uint64_t(learned_) * 4 / 10);
        if (recovery_) threshold_ = (std::min)(threshold_,ceiling_);
        frameBest_ = 0;
        draws_ = largest_ = 0;
    }
    void Reset() noexcept { draws_ = frameBest_ = largest_ = learned_ = threshold_ = missed_ = withheld_ = ceiling_ = recovery_ = 0; }
    uint64_t Copies() const noexcept { return copies_; }
    uint32_t Threshold() const noexcept { return threshold_; }

private:
    uint32_t minDraws_;
    uint32_t draws_ = 0, frameBest_ = 0, learned_ = 0, threshold_ = 0, missed_ = 0;
    uint32_t withheld_ = 0, ceiling_ = 0, recovery_ = 0;
    uint32_t largest_ = 0;
    uint64_t copies_ = 0;
};

// ---------------------------------------------------------------- how a velocity texture's values become pixels
// The composer writes one convention whatever the game stores: render-size pixels, from this frame's position to the
// previous frame's, +Y down. A hypothesis says how a stored value maps to that:
//     pixels = (stored - bias) * scale        per axis, scale carrying units and sign
// Stored values of the "nothing was written here" marker give zero.
enum class Bias : uint8_t
{
    eNone = 0,       // signed or float values, used as they are
    eHalf = 1,       // unsigned values centred on one half, spanning -1..1
    eUnreal = 2,     // Unreal Engine 4: (stored - 32767/65535) / (0.499 * 0.5), and a stored x of 0 is "no data"
    // Unreal Engine 5 on shader model 5 and later: the same packing around a square-root curve, so that small moves keep
    // more of the 16 bits. With e what eUnreal gives, the vector is e * |e| / 2. Read as eUnreal, a move of one pixel at
    // 1920 across comes out as 44: no straight reading fits such a texture.
    eUnreal5 = 3,
};
enum class Units : uint8_t
{
    eUv = 0,         // 1 is the whole screen
    eNdc = 1,        // 2 is the whole screen
    ePixels = 2,
};
struct Hypothesis
{
    Bias bias = Bias::eNone;
    Units units = Units::eUv;
    int8_t signX = 1, signY = 1;
    // The texture's rows run the other way from the presented image's: the texel that belongs to a pixel is in the
    // mirrored row. An engine that draws its scene upside down and turns the picture over at the end stores it so
    // (Unity on Direct3D; Subnautica's depth and motion textures, 13 Nov 2026). The signs are what the stored values
    // need after that, in the image's own directions.
    bool flipped = false;
    // V1.8 game inputs: a reading of the scale the game declared to its upscaler or frame generator (pixels at the
    // texture's size per stored unit, units ePixels), multiplied in after the sign. 1 for every reading BuildHypotheses
    // makes.
    float factorX = 1.0f, factorY = 1.0f;
    bool declared = false;
};
inline constexpr uint32_t kMaxHypotheses = 32;

// The hypotheses worth testing for a view format. Float and signed formats: 3 units x 4 signs. Unsigned formats: Unreal
// Engine 4's and 5's encodings (fixed units) x 4 signs, and the centred reading in 2 units x 4 signs. The centred reading
// in uv is left out: it says what Unreal Engine 4's does to 0.2 %, and a set with the same reading in it twice can never
// have one that is clearly the best (Dominant; 75 of 75 tables in the logs up to 22 Dec 2026 had the pair side by side).
// Then all of them once more with the rows mirrored. The upright readings come first: where the picture cannot tell two readings apart, the
// earlier one is taken.
inline uint32_t BuildHypotheses(DXGI_FORMAT viewFormat, Hypothesis out[kMaxHypotheses]) noexcept
{
    static constexpr int8_t kSigns[4][2] = {{1, 1}, {-1, -1}, {1, -1}, {-1, 1}};
    uint32_t count = 0;
    if (!VelocityRank(viewFormat)) return 0;
    for (int pass = 0; pass < 2; ++pass) {
        const bool flipped = pass != 0;
        const auto add = [&](Bias bias, Units units) {
            for (const auto& sign : kSigns)
                if (count < kMaxHypotheses) out[count++] = Hypothesis{bias, units, sign[0], sign[1], flipped};
        };
        if (UnormVelocity(viewFormat)) {
            add(Bias::eUnreal, Units::eNdc);
            add(Bias::eUnreal5, Units::eNdc);
            add(Bias::eHalf, Units::eNdc);
            add(Bias::eHalf, Units::ePixels);
        } else {
            add(Bias::eNone, Units::eUv);
            add(Bias::eNone, Units::eNdc);
            add(Bias::eNone, Units::ePixels);
        }
    }
    return count;
}
// The readings that take the other view of which way up the texture is, with the same encoding, units and X sign
// (two: one for each Y sign). Motion that is alike above and below the middle of the screen cannot tell a reading
// from one of them: a camera turning left or right, a picture that scrolls. Returns how many were written.
inline uint32_t FlipPartners(const Hypothesis* set, uint32_t count, uint32_t index, uint32_t out[2]) noexcept
{
    uint32_t found = 0;
    if (!set || index >= count) return 0;
    for (uint32_t other = 0; other < count && found < 2; ++other)
        if (set[other].bias == set[index].bias && set[other].units == set[index].units && set[other].signX == set[index].signX
            && set[other].flipped != set[index].flipped && set[other].declared == set[index].declared)
            out[found++] = other;
    return found;
}
// V1.8 game inputs: the readings of a vector texture a game handed its upscaler or frame generator with a declared
// scale (stored x scale = pixels at the texture's size): the declared reading first, which the feed takes as proven
// (Audit::Carry) for the watch to check, its other three signs, the four of them mirrored, then BuildHypotheses'
// readings of the format as far as there is room. Returns how many were written.
inline uint32_t BuildDeclaredHypotheses(DXGI_FORMAT viewFormat, float scaleX, float scaleY, Hypothesis out[kMaxHypotheses]) noexcept
{
    static constexpr int8_t kSigns[4][2] = {{1, 1}, {-1, -1}, {1, -1}, {-1, 1}};
    uint32_t count = 0;
    for (int pass = 0; pass < 2; ++pass)
        for (const auto& sign : kSigns) {
            Hypothesis reading{Bias::eNone, Units::ePixels, sign[0], sign[1], pass != 0};
            reading.factorX = scaleX;
            reading.factorY = scaleY;
            reading.declared = true;
            out[count++] = reading;
        }
    Hypothesis generic[kMaxHypotheses]{};
    const uint32_t more = BuildHypotheses(viewFormat, generic);
    for (uint32_t i = 0; i < more && count < kMaxHypotheses; ++i) out[count++] = generic[i];
    return count;
}
// The declared readings follow the scale the game declares this frame (a dynamic resolution changes it).
inline void SetDeclaredScale(Hypothesis* set, uint32_t count, float scaleX, float scaleY) noexcept
{
    for (uint32_t i = 0; set && i < count; ++i)
        if (set[i].declared) {
            set[i].factorX = scaleX;
            set[i].factorY = scaleY;
        }
}

// floor.2: the same reading taken against the image turned upside down. A game that draws its scene into a texture
// stored upside down (Unity on Direct3D) is compared against that texture at its scene event and against the presented
// frame, the right way up, elsewhere; the velocity texture stays as it is. A reading of it is so relative to the image
// it was compared with: against the turned image the texel that belongs to a pixel is in the other row, and the
// vector's Y runs the other way (Subnautica, 5 Dec 2026: plain/uv/x-/y- against the camera's texture, plain/uv/x-/y+/flip
// against the presented frame). `out[i]` is the index of hypothesis i's counterpart: the same encoding, units and X
// sign, the other Y sign and the other way up. False when a hypothesis has none in the set (then `out` says nothing).
inline bool MirrorMap(const Hypothesis* set, uint32_t count, uint32_t out[kMaxHypotheses]) noexcept
{
    if (!set || !count || count > kMaxHypotheses) return false;
    for (uint32_t index = 0; index < count; ++index) {
        bool found = false;
        for (uint32_t other = 0; other < count && !found; ++other)
            if (set[other].bias == set[index].bias && set[other].units == set[index].units && set[other].signX == set[index].signX
                && set[other].signY == -set[index].signY && set[other].flipped != set[index].flipped
                && set[other].declared == set[index].declared) {   // V1.8: a game's declared reading turns into its own kind
                out[index] = other;
                found = true;
            }
        if (!found) return false;
    }
    return true;
}

// What the composer's shader needs for one hypothesis at one size.
struct Decode
{
    float biasX = 0, biasY = 0, scaleX = 0, scaleY = 0;
    uint32_t curve = 0;      // 1: pixels = e * |e| * scale with e = stored - bias (Bias::eUnreal5), not e * scale
    uint32_t marker = 0;     // 1: a stored x of exactly 0 is "no data"
    uint32_t flipped = 0;    // 1: the texel that belongs to a pixel is in the mirrored row
};
inline Decode DecodeOf(const Hypothesis& hypothesis, uint32_t width, uint32_t height) noexcept
{
    Decode decode;
    float span = 1.0f;       // the stored-value range that spans one unit
    switch (hypothesis.bias) {
    case Bias::eHalf: decode.biasX = decode.biasY = 0.5f; span = 2.0f; break;
    case Bias::eUnreal:
        decode.biasX = decode.biasY = 32767.0f / 65535.0f;
        span = 1.0f / (0.499f * 0.5f);
        decode.marker = 1;
        break;
    case Bias::eUnreal5:
        decode.biasX = decode.biasY = 32767.0f / 65535.0f;
        span = 0.5f / ((0.499f * 0.5f) * (0.499f * 0.5f));
        decode.marker = 1;
        decode.curve = 1;
        break;
    default: break;
    }
    float unitX = 1.0f, unitY = 1.0f;
    switch (hypothesis.units) {
    case Units::eUv: unitX = float(width); unitY = float(height); break;
    case Units::eNdc: unitX = 0.5f * float(width); unitY = 0.5f * float(height); break;
    default: break;
    }
    decode.scaleX = float(hypothesis.signX) * span * unitX * hypothesis.factorX;
    decode.scaleY = float(hypothesis.signY) * span * unitY * hypothesis.factorY;
    decode.flipped = hypothesis.flipped ? 1 : 0;
    return decode;
}
// The same decoding on the CPU, for the tests and for logging a sample.
inline void DecodeValue(const Decode& decode, float storedX, float storedY, float& pixelsX, float& pixelsY) noexcept
{
    pixelsX = pixelsY = 0.0f;
    if (decode.marker && storedX == 0.0f) return;
    float x = storedX - decode.biasX, y = storedY - decode.biasY;
    if (decode.curve) {
        x *= std::fabs(x);
        y *= std::fabs(y);
    }
    pixelsX = x * decode.scaleX;
    pixelsY = y * decode.scaleY;
}
inline void DescribeHypothesis(const Hypothesis& hypothesis, char* text, size_t count) noexcept
{
    static constexpr const char* kBias[] = {"plain", "half", "unreal", "unreal5"};
    static constexpr const char* kUnits[] = {"uv", "ndc", "pixels"};
    if (hypothesis.declared) {   // V1.8: the game's own declaration, its signs and way up
        snprintf(text, count, "game/x%c/y%c%s", hypothesis.signX < 0 ? '-' : '+', hypothesis.signY < 0 ? '-' : '+',
            hypothesis.flipped ? "/flip" : "");
        return;
    }
    snprintf(text, count, "%s/%s/x%c/y%c%s", kBias[size_t(hypothesis.bias) % 4], kUnits[size_t(hypothesis.units) % 3],
        hypothesis.signX < 0 ? '-' : '+', hypothesis.signY < 0 ? '-' : '+', hypothesis.flipped ? "/flip" : "");
}

// ---------------------------------------------------------------- when a decoding counts as proven
// The audit (composer) compares two consecutive frames at a grid of sample points. For every hypothesis it sums
// |luma_now(p) - luma_before(p + vector(p))|, and once |luma_now(p) - luma_before(p)|, the cost of claiming nothing
// moved. Sums are in 8-bit luma steps. A right decoding roughly halves the cost while the camera moves; a wrong one
// leaves it where it was or makes it worse. The 10 Nov Subnautica captures, against the presented image: 0.50 and
// 0.67 for the right reading, which has the rows mirrored; 0.90 and 0.93 for the best upright one; 1.02 to 1.34 for
// the rest.
//
// The same pass measures which way up the depth is (Orientation, below): at the sample points where the depth has
// an edge, the image's luma step, with the depth read as stored and read with its rows mirrored.
struct OrientSums
{
    uint32_t edges[2]{};                          // sample points with a depth edge: [0] as stored, [1] rows mirrored
    uint32_t steps[2]{};                          // the image's luma step summed over them, in 8-bit steps
};
// Only sample points where the velocity texture holds something, read as stored or with its rows mirrored, are
// compared. Where it holds nothing either way every reading says "nothing moved", so such a point cannot tell them
// apart; counted, it pulls every reading towards "nothing moved". The 13 Nov Subnautica run of alpha.2 counted
// pairs in which the camera stood still while caustics, particles and the sub-pixel jitter changed the picture:
// the texture was empty, every reading cost 1.000, and a proven reading was dropped and then rejected while it
// was still the cheapest in 48 of 48 pairs.
struct AuditPair
{
    uint32_t samples = 0;                         // sample points compared: the texture holds something there
    uint32_t noData = 0;                          // grid points left out: marker or exactly zero values either way
    uint64_t still = 0;                           // the "nothing moved" cost
    uint64_t warped[kMaxHypotheses]{};            // each hypothesis' cost
    // False: the frame only measured the depth's orientation, and the four members above say nothing.
    bool compared = true;
    OrientSums orient{};
    // With the orientation (flat2d.1): the grid's points, and those where the stored depth differs at all from one
    // neighbour to the other (DepthContents). No points: the depth was not measured.
    uint32_t depthPoints = 0, depthVaried = 0;
    bool alternative = false;
    uint64_t depthKey = 0, velocityKey = 0;
    uint32_t velocityWidth = 0, velocityHeight = 0;
    DXGI_FORMAT velocityFormat = DXGI_FORMAT_UNKNOWN;
};

// A pair counts when the picture really moved where the texture holds something: a mean "nothing moved" cost of
// this many luma steps per sample...
inline constexpr double kMinStillCost = 1.5;
// ...over at least this many samples. A camera standing still leaves a velocity texture empty but for what moves
// on its own: such a pair is skipped, however much the picture changed.
inline constexpr uint32_t kMinAuditSamples = 2000;
// V1.8.1: with a reading the game declared, a pair in which every reading, the opposite ones too, costs within this share
// of "nothing moved" tells nothing about it: the vectors were next to zero, as a camera standing still leaves them, and
// the picture changed for another reason. Enshrouded, 22 Dec 2026: vectors just off zero nearly everywhere, and a menu
// opening over the still scene counted 48 such pairs in 1.2 s, three times over.
inline constexpr double kNeutralShare = 0.02;
// gameprofile.7: and with a reading expected beforehand (Audit::Hint, Hold, Carry). Fallout 4, 22 Dec 2026: the player
// stood still, DLSS's sub-pixel offset alone changed the picture, and 48 such pairs rejected the right reading every two
// seconds, taking the game to its full size and down again each time.
// Unless the picture's own camera fit moved by this many pixels: vectors that say nothing then are wrong.
inline constexpr double kCameraMovedPixels = 1.5;
// Proven: at least this many counted pairs, the best hypothesis' total cost at most this share of "nothing moved",
// and it was (within 5 %) the cheapest in at least three quarters of them.
inline constexpr uint32_t kMinAuditPairs = 12;
inline constexpr double kProvenRatio = 0.72;
inline constexpr double kWinShare = 0.75;
// Also proven: a reading that was the cheapest in nearly every pair, costs at most kDominantRatio of "nothing moved",
// and every other reading costs at least kDominantMargin times as much. Where the game leaves most of the picture
// without vectors, what changes there (fog, lights, particles) keeps even the right reading's total near "nothing
// moved": Subnautica, 14 Nov 2026, rejected the right reading after 48 pairs at 0.748, having won 46 of them, every
// other reading at 0.97 or more; the proof came 23 s later, and DLSS waited for it.
inline constexpr double kDominantWinShare = 0.9;
inline constexpr double kDominantRatio = 0.85;
inline constexpr double kDominantMargin = 1.2;
// Rejected: this many counted pairs and still nothing proven (no hypothesis under the ratio, or the cheapest one
// was the cheapest in too few of them). The texture is not velocity (or not in any encoding tested), and the next
// candidate gets its turn.
inline constexpr uint32_t kRejectAuditPairs = 48;
// Two readings whose total costs are this close cannot be told apart: the earlier one in BuildHypotheses' order is taken, so the pick does not flip.
inline constexpr double kTieShare = 1.005;
// After proof the audit keeps running at a low rate. A proven decoding whose cost over the last window is at least
// this share of "nothing moved" is dropped: it does no better than zero vectors (the game changed what the texture
// holds, or stopped writing it). Slow turns and animated scenery bring a right reading close to 1 without passing
// it; alpha.2 dropped right readings at 0.95.
inline constexpr double kLostRatio = 1.0;
inline constexpr uint32_t kWatchWindowPairs = 8;
// The proof goes only after this many such windows in a row. One window can be the picture's own doing: Elden Ring,
// 24 Nov 2026, dropped its proven reading (watch 1.000) when HDR was switched in the menu, the whole picture changing
// its brightness between two frames, and DLSS-G ran on zero vectors ("fluid-like and distorted") until a resize.
inline constexpr uint32_t kLostWindows = 2;
// A reading that was proven (or carried over as proven) and then lost is proven again on this looser bar when the
// picture makes it the best again, with kWinShare of the pairs: Elden Ring learned again in the menu and found the
// same reading best twice, at 0.741 and 0.782, over kProvenRatio; zero vectors stood instead.
inline constexpr double kReprovenRatio = 0.85;
// gameprofile.1: a reading expected beforehand (Audit::Hint: proven on an earlier run of this game, or the one its engine
// is known to use, engine_motion.h) is proven after this many pairs when it was the cheapest in every one of them, meets
// kProvenRatio and is clearly the best (Dominant, and apart from its FlipPartners). Later it meets the looser bar a
// reading proven before does (kReprovenRatio). Up to 22 Dec 2026 the early proof asked for a cost under 0.45, which right
// readings seldom have (0.32 to 0.80): 3 of 38 hinted proofs in the logs came early. No verdict in those logs that
// named another reading had the expected one the cheapest in every pair.
inline constexpr uint32_t kHintPairs = 4;
// Which way up the texture is counts as known once the reading costs under this share of either of its
// FlipPartners. Until then the proven reading's vectors are used (they are the partners' vectors too on everything
// seen so far), every frame is still compared, and a partner that turns out this much cheaper takes over.
inline constexpr double kPartnerShare = 0.9;
// The sums that settle it are halved every this many counted pairs, so a long turn on the spot cannot outweigh the
// first steps forward; nothing is settled on fewer than kMinOpenPairs.
inline constexpr uint32_t kOpenWindowPairs = 64;
inline constexpr uint32_t kMinOpenPairs = 4;
// A rejected texture is tried again after this many presented frames, twice as many after each further rejection
// up to kRetryFramesMax: the first second of movement may have been a fade or a cut (Subnautica, 13 Nov 2026: 48
// pairs were counted within a second, and the rejection stood for the rest of the run).
inline constexpr uint32_t kRetryFrames = 900;
inline constexpr uint32_t kRetryFramesMax = 7200;
// motionkeep.3: the wait of a texture whose kind of vectors was proven in this session already (Audit::Hold, or proven
// itself before): it is velocity, and the picture could not show it for a while. Not doubled.
inline constexpr uint32_t kRetryHeldFrames = 60;

enum class AuditState : uint32_t { eLearning = 0, eProven = 1, eRejected = 2 };
inline const char* AuditStateName(AuditState state) noexcept
{
    return state == AuditState::eProven ? "proven" : state == AuditState::eRejected ? "rejected" : "learning";
}

class Audit
{
public:
    // `set`: the hypotheses behind the sums' indices, for FlipPartners. Without it no reading has partners, and
    // which way up the texture is counts as known with the proof.
    void Start(uint32_t hypotheses, const Hypothesis* set = nullptr) noexcept
    {
        *this = Audit{};
        count_ = std::min(hypotheses, kMaxHypotheses);
        declared_ = set && count_ && set[0].declared;
        for (uint32_t i = 0; i < count_; ++i) partnerCount_[i] = uint8_t(FlipPartners(set, count_, i, partners_[i]));
    }
    // The same game's velocity texture made again at another size, in the same format (its resolution changed): the
    // reading proven on the old one starts proven on this one, so DLSS does not wait for the picture to prove it
    // again. The watch takes it back as it would any proof the picture stops bearing out. `best` out of range, or
    // nothing proven before: as Start.
    void Carry(uint32_t hypotheses, const Hypothesis* set, uint32_t best, bool flipKnown) noexcept
    {
        Start(hypotheses, set);
        if (best >= count_) return;
        best_ = best;
        state_ = AuditState::eProven;
        flipKnown_ = flipKnown;
        expected_ = true;
    }
    // floor.2: the image the picture is compared with was turned over (MirrorMap): every reading's sums, wins and the
    // proof go to its counterpart, which says against the new image what the reading said against the old one. The
    // counts of what went wrong before stay. `map` from MirrorMap over the set Start was given.
    // Cached readings must win on this run. Four strong independent observations
    // can confirm a matching layout early, otherwise the normal audit continues.
    void Hint(uint32_t index) noexcept
    {
        hint_ = index < count_ ? index : UINT32_MAX;
        expected_ = expected_ || Hinted();
    }
    bool Hinted() const noexcept { return hint_ < count_; }
    // The reading proven earlier in this session on another texture of the same format: held as one lost on this
    // texture is (kReprovenRatio, kRetryHeldFrames). It proves nothing by itself.
    void Hold(uint32_t index) noexcept
    {
        if (index >= count_) return;
        held_ = true;
        heldBest_ = index;
        expected_ = true;
    }

    void Mirror(const uint32_t map[kMaxHypotheses]) noexcept
    {
        if (!map || !count_) return;
        std::array<uint64_t, kMaxHypotheses> warped{}, open{};
        std::array<uint32_t, kMaxHypotheses> wins{};
        for (uint32_t i = 0; i < count_; ++i) {
            const uint32_t j = map[i] < count_ ? map[i] : i;
            warped[j] = warped_[i];
            open[j] = open_[i];
            wins[j] = wins_[i];
        }
        warped_ = warped;
        open_ = open;
        wins_ = wins;
        if (best_ < count_ && map[best_] < count_) best_ = map[best_];
        if (heldBest_ < count_ && map[heldBest_] < count_) heldBest_ = map[heldBest_];
        if (hint_ < count_) Hint(map[hint_]);
    }
    AuditState State() const noexcept { return state_; }
    uint32_t Best() const noexcept { return best_; }
    uint32_t Pairs() const noexcept { return pairs_; }
    uint32_t Skipped() const noexcept { return skipped_; }
    // The best hypothesis' cost as a share of "nothing moved" over everything counted (1 before any pair counted).
    double BestRatio() const noexcept { return Ratio(best_); }
    double Ratio(uint32_t index) const noexcept { return still_ && index < count_ ? double(warped_[index]) / double(still_) : 1.0; }
    uint32_t Wins(uint32_t index) const noexcept { return index < count_ ? wins_[index] : 0; }
    // Of the grid points in counted pairs, the share left out because the texture held nothing there.
    double NoDataShare() const noexcept { return samples_ + noData_ ? double(noData_) / double(samples_ + noData_) : 0.0; }
    // The proven reading's cost over the last finished watch window, as a share of "nothing moved" (0 before one).
    double WatchRatio() const noexcept { return watchRatio_; }
    uint32_t Windows() const noexcept { return windows_; }       // watch windows finished since the proof
    // Proven, and the picture has told the reading from its FlipPartners: whether the texture is upside down is as
    // sure as the reading. False while that is open; the feed then compares every frame as it does while learning.
    bool FlipKnown() const noexcept { return state_ == AuditState::eProven && flipKnown_; }
    bool FlipOpen() const noexcept { return state_ == AuditState::eProven && !flipKnown_; }
    uint32_t Turns() const noexcept { return turns_; }             // times a partner took over after the proof
    uint32_t Rejections() const noexcept { return rejections_; }

    // Once per presented frame. True when a rejected texture's wait is over and learning has started again.
    bool Rest() noexcept
    {
        if (state_ != AuditState::eRejected || !count_) return false;
        const uint32_t doubled = kRetryFrames << std::min(rejections_ ? rejections_ - 1 : 0u, 3u);
        if (++resting_ < (held_ ? kRetryHeldFrames : std::min(doubled, kRetryFramesMax))) return false;
        Relearn();
        return true;
    }

    // A pair of frames was compared. Returns the state after it. `cameraMoved`: the picture's own camera fit moved
    // (kCameraMovedPixels); without one, a pair that tells nothing of a declared or expected reading is left out
    // (kNeutralShare), and an expected one is not rejected on pairs that were mostly such: they are counted afresh.
    AuditState Add(const AuditPair& pair, bool cameraMoved = true) noexcept
    {
        if (!count_ || state_ == AuditState::eRejected) return state_;
        if (pair.samples < kMinAuditSamples || double(pair.still) < kMinStillCost * double(pair.samples)) {
            ++skipped_;
            return state_;
        }
        if ((declared_ || expected_) && !cameraMoved && Neutral(pair)) {
            ++skipped_;
            return state_;
        }
        if (state_ == AuditState::eProven) {
            if (!flipKnown_) Settle(pair);
            return Watch(pair);
        }
        ++pairs_;
        if (cameraMoved) ++moved_;
        still_ += pair.still;
        samples_ += pair.samples;
        noData_ += pair.noData;
        uint64_t cheapest = UINT64_MAX;
        for (uint32_t i = 0; i < count_; ++i) {
            warped_[i] += pair.warped[i];
            cheapest = std::min(cheapest, pair.warped[i]);
        }
        for (uint32_t i = 0; i < count_; ++i)
            if (double(pair.warped[i]) <= double(cheapest) * 1.05 + 1.0) ++wins_[i];
        uint32_t lowest = 0;
        for (uint32_t i = 1; i < count_; ++i)
            if (warped_[i] < warped_[lowest]) lowest = i;
        best_ = lowest;
        for (uint32_t i = 0; i < lowest; ++i)
            if (double(warped_[i]) <= double(warped_[lowest]) * kTieShare) { best_ = i; break; }
        const bool under = BestRatio() <= kProvenRatio && double(wins_[best_]) >= kWinShare * double(pairs_);
        const bool again = ((held_ && best_ == heldBest_) || best_ == hint_) && BestRatio() <= kReprovenRatio
            && double(wins_[best_]) >= kWinShare * double(pairs_);
        const bool revalidated = pairs_ >= kHintPairs && best_ == hint_ && wins_[best_] == pairs_ && BestRatio() <= kProvenRatio
            && Apart(warped_) && Dominant();
        if (revalidated || (pairs_ >= kMinAuditPairs && (under || again || Dominant()))) {
            state_ = AuditState::eProven;
            watchStill_ = watchWarped_ = 0;
            watchPairs_ = 0;
            lostWindows_ = 0;
            watchRatio_ = 0.0;
            windows_ = 0;
            open_.fill(0);
            openPairs_ = 0;
            flipKnown_ = Apart(warped_);
        } else if (pairs_ >= kRejectAuditPairs && expected_ && moved_ * 2 < pairs_) {
            Recount();
        } else if (pairs_ >= kRejectAuditPairs) {
            state_ = AuditState::eRejected;
            ++rejections_;
            resting_ = 0;
        }
        return state_;
    }

    // The best reading is the cheapest in nearly every pair counted, well under "nothing moved", and clearly cheaper
    // than every other reading (kDominantWinShare, kDominantRatio, kDominantMargin).
    bool Dominant() const noexcept
    {
        if (!pairs_ || double(wins_[best_]) < kDominantWinShare * double(pairs_) || BestRatio() > kDominantRatio) return false;
        for (uint32_t i = 0; i < count_; ++i)
            if (i != best_ && double(warped_[i]) < kDominantMargin * double(warped_[best_])) return false;
        return true;
    }

private:
    bool Neutral(const AuditPair& pair) const noexcept
    {
        for (uint32_t i = 0; i < count_; ++i)
            if (std::fabs(double(pair.warped[i]) - double(pair.still)) > kNeutralShare * double(pair.still)) return false;
        return true;
    }
    // The best reading costs clearly less than each of its partners (always, for a reading without partners).
    bool Apart(const std::array<uint64_t, kMaxHypotheses>& sums) const noexcept
    {
        for (uint32_t i = 0; i < partnerCount_[best_]; ++i)
            if (!(double(sums[best_]) < kPartnerShare * double(sums[partners_[best_][i]]))) return false;
        return true;
    }
    // Proven, with a partner the picture has not told it from yet. The pairs since the proof decide: the reading
    // stays, or the partner that is clearly cheaper takes over (the texture is the other way up after all).
    void Settle(const AuditPair& pair) noexcept
    {
        for (uint32_t i = 0; i < count_; ++i) open_[i] += pair.warped[i];
        if (++openPairs_ >= kOpenWindowPairs) {
            for (uint64_t& sum : open_) sum /= 2;
            openPairs_ /= 2;
        }
        if (openPairs_ < kMinOpenPairs) return;
        uint32_t cheapest = best_;
        for (uint32_t i = 0; i < partnerCount_[best_]; ++i)
            if (open_[partners_[best_][i]] < open_[cheapest]) cheapest = partners_[best_][i];
        if (cheapest != best_ && double(open_[cheapest]) < kPartnerShare * double(open_[best_])) {
            best_ = cheapest;
            ++turns_;
            watchStill_ = watchWarped_ = 0;
            watchPairs_ = 0;
        }
        flipKnown_ = Apart(open_);
    }
    AuditState Watch(const AuditPair& pair) noexcept
    {
        watchStill_ += pair.still;
        watchWarped_ += pair.warped[best_];
        if (++watchPairs_ < kWatchWindowPairs) return state_;
        const bool lost = double(watchWarped_) >= kLostRatio * double(watchStill_);
        watchRatio_ = watchStill_ ? double(watchWarped_) / double(watchStill_) : 1.0;
        ++windows_;
        watchStill_ = watchWarped_ = 0;
        watchPairs_ = 0;
        lostWindows_ = lost ? lostWindows_ + 1 : 0;
        if (lostWindows_ >= kLostWindows) {
            // Learn again from nothing: the hypotheses stay, the sums go; the reading held is remembered, for the
            // looser bar (kReprovenRatio).
            ++losses_;
            Relearn();
        }
        return state_;
    }
    // The pairs counted so far say nothing either way: learning goes on from none, with what is expected.
    void Recount() noexcept
    {
        pairs_ = moved_ = 0;
        still_ = samples_ = noData_ = 0;
        warped_.fill(0);
        wins_.fill(0);
    }
    // The sums go; the hypotheses, their partners and the counts of what went wrong before stay.
    void Relearn() noexcept
    {
        if (state_ == AuditState::eProven) {
            held_ = true;
            heldBest_ = best_;
        }
        lostWindows_ = 0;
        hint_ = UINT32_MAX;
        best_ = pairs_ = moved_ = skipped_ = 0;
        still_ = samples_ = noData_ = 0;
        warped_.fill(0);
        wins_.fill(0);
        open_.fill(0);
        openPairs_ = 0;
        state_ = AuditState::eLearning;
        flipKnown_ = false;
        watchStill_ = watchWarped_ = 0;
        watchPairs_ = 0;
        resting_ = 0;
    }

public:
    uint32_t Losses() const noexcept { return losses_; }
    // A reading was proven before the last loss, and which (the looser bar applies to it).
    bool Held() const noexcept { return held_; }
    uint32_t HeldBest() const noexcept { return heldBest_; }

private:
    bool declared_ = false;                    // the first reading is the game's own declaration (BuildDeclaredHypotheses)
    uint32_t hint_ = UINT32_MAX;
    bool expected_ = false;                    // a reading was expected of this texture (Hint, Hold, Carry), for good
    uint32_t moved_ = 0;                       // of the pairs counted, those in which the camera moved
    uint32_t count_ = 0, best_ = 0, pairs_ = 0, skipped_ = 0, losses_ = 0;
    uint64_t still_ = 0, samples_ = 0, noData_ = 0;
    std::array<uint64_t, kMaxHypotheses> warped_{};
    std::array<uint32_t, kMaxHypotheses> wins_{};
    AuditState state_ = AuditState::eLearning;
    uint64_t watchStill_ = 0, watchWarped_ = 0;
    uint32_t watchPairs_ = 0;
    uint32_t partners_[kMaxHypotheses][2]{};
    uint8_t partnerCount_[kMaxHypotheses]{};
    std::array<uint64_t, kMaxHypotheses> open_{};
    uint32_t openPairs_ = 0, turns_ = 0, rejections_ = 0, resting_ = 0;
    bool flipKnown_ = false;
    double watchRatio_ = 0.0;
    uint32_t windows_ = 0;
    // Lost watch windows in a row (kLostWindows), and the reading proven before the last loss (kReprovenRatio).
    uint32_t lostWindows_ = 0, heldBest_ = 0;
    bool held_ = false;
};

// ---------------------------------------------------------------- which way up the scene's depth is
// A proven velocity reading says it (the scene's targets are drawn the same way up). Without one the picture does:
// where the depth has an edge (two neighbours whose distances differ by more than 15 %), the image usually
// changes too. The composer sums the image's luma step at the sample points with a depth edge, with the depth read
// as stored and read with its rows mirrored (OrientSums). A frame votes for the reading whose edges lie on the
// steeper luma, and enough votes one way settle it. It needs no movement.
// (The 10 Nov Subnautica captures, where everything is upside down: 46 frames voted mirrored, 6 as stored, 10
// neither; the mean step at edges was 25.8 mirrored against 9.2 as stored in one run, 10.3 against 8.7 in the other.)
inline constexpr double kOrientEdgeShare = 0.15;      // the composer's edge rule: |a - b| over the larger of the two
inline constexpr uint32_t kMinOrientEdges = 200;      // a frame votes with at least this many edge points either way
inline constexpr double kOrientShare = 1.25;          // and one mean step this many times the other
inline constexpr uint32_t kMinOrientVotes = 24;
inline constexpr uint32_t kOrientMajority = 3;        // settled: this many times the other side's votes
inline constexpr uint32_t kOrientWindowVotes = 512;   // both counts are halved here, so a verdict can be outvoted
enum class Orient : uint32_t { eUnknown = 0, eUpright = 1, eFlipped = 2 };
inline const char* OrientName(Orient orient) noexcept
{
    return orient == Orient::eUpright ? "upright" : orient == Orient::eFlipped ? "flipped" : "unknown";
}
class Orientation
{
public:
    void Reset() noexcept { *this = Orientation{}; }
    // floor.2: the image the edges are measured against was turned over: what was "as stored" is "mirrored" now.
    void Mirror() noexcept
    {
        std::swap(votes_[0], votes_[1]);
        verdict_ = verdict_ == Orient::eUpright ? Orient::eFlipped : verdict_ == Orient::eFlipped ? Orient::eUpright : verdict_;
    }
    Orient Verdict() const noexcept { return verdict_; }
    uint32_t Votes(bool flipped) const noexcept { return votes_[flipped ? 1 : 0]; }
    uint32_t Neither() const noexcept { return neither_; }
    Orient Add(const OrientSums& sums) noexcept
    {
        if (sums.edges[0] < kMinOrientEdges || sums.edges[1] < kMinOrientEdges) return verdict_;
        const double stored = double(sums.steps[0]) / double(sums.edges[0]);
        const double mirrored = double(sums.steps[1]) / double(sums.edges[1]);
        if (stored > kOrientShare * mirrored) ++votes_[0];
        else if (mirrored > kOrientShare * stored) ++votes_[1];
        else {
            ++neither_;
            return verdict_;
        }
        if (votes_[0] + votes_[1] >= kOrientWindowVotes) {
            votes_[0] /= 2;
            votes_[1] /= 2;
        }
        if (votes_[0] >= kMinOrientVotes && votes_[0] >= kOrientMajority * votes_[1]) verdict_ = Orient::eUpright;
        else if (votes_[1] >= kMinOrientVotes && votes_[1] >= kOrientMajority * votes_[0]) verdict_ = Orient::eFlipped;
        return verdict_;
    }

private:
    uint32_t votes_[2]{};
    uint32_t neither_ = 0;
    Orient verdict_ = Orient::eUnknown;
};

// Whether the scene's depth target holds a scene (flat2d.1). It is found by the draws made while it was bound, and a 2D
// game often keeps one bound for all its sprites without ever writing to it. It then holds what it was cleared to
// everywhere, and taken for the scene's depth it put DLSS, and the camera offset DLSS needs, on a game drawn in layers. So the
// composer counts where the stored depth changes at all from one place to the next: any 3D scene does over most of the
// screen, seen from any side. A target where it did once is the scene's from then on (a camera may look into an empty
// sky); one where it did not for kFlatDepthFrames measured frames holds nothing, until it does.
// flat2d.7: behind a flat camera that is not enough (FlatPicture). A 2D game can have a prop or two that do write to it,
// and a few hundred points of a small house made Hell Maiden a 3D game for as long as it was in view. There the depth has
// to change in a good part of the picture, kFlatDepthFrames measured frames in a row: Full.
inline constexpr uint32_t kFlatDepthFrames = 24;
inline constexpr uint32_t kVariedDepthShare = 200;   // a frame shows a scene when one point in this many differs
inline constexpr uint32_t kFullDepthShare = 10;      // and one that fills the picture when one in this many does
class DepthContents
{
public:
    void Start(uint64_t key) noexcept { *this = DepthContents{}; key_ = key; }
    // A frame's measurement of target `key`. True: whether the target counts as empty changed with it.
    bool Add(uint64_t key, uint32_t points, uint32_t varied) noexcept
    {
        if (!key || key != key_ || !points) return false;
        most_ = std::max(most_, float(varied) / float(points));
        if (full_ < kFlatDepthFrames) full_ = uint64_t(varied) * kFullDepthShare >= points ? full_ + 1 : 0;
        if (scene_) return false;
        if (uint64_t(varied) * kVariedDepthShare >= points) {
            const bool empty = flat_ >= kFlatDepthFrames;
            scene_ = true;
            flat_ = 0;
            return empty;
        }
        if (flat_ >= kFlatDepthFrames) return false;
        return ++flat_ == kFlatDepthFrames;
    }
    bool Empty(uint64_t key) const noexcept { return key && key == key_ && flat_ >= kFlatDepthFrames; }
    // Nothing more to measure: the target held a scene. Behind a flat camera it is measured on, until Full.
    bool Settled(uint64_t key) const noexcept { return key && key == key_ && scene_; }
    bool Full(uint64_t key) const noexcept { return key && key == key_ && full_ >= kFlatDepthFrames; }
    // The largest share of a frame's points that differed, 0 to 1.
    float Most() const noexcept { return most_; }
    const char* Name() const noexcept { return scene_ ? "scene" : flat_ >= kFlatDepthFrames ? "empty" : "unknown"; }

private:
    uint64_t key_ = 0;
    uint32_t flat_ = 0, full_ = 0;
    float most_ = 0.0f;
    bool scene_ = false;
};

// Whether a frame's picture is a flat one, a 2D game's (flat2d.6): no depth for DLSS, and no motion made up for the
// generator, which finds its own. The depth target's contents say so (DepthContents), or the game's main camera does where
// they don't: `orthographic`, it projects without perspective (unity_screen::MainCameraProjection). Hell Maiden's depth
// target was found and never copied on DirectX 11 (22 Dec), so its contents were never seen. A 3D game may look through such
// a camera too: there the depth has the last word, as soon as it was seen to fill the picture. A camera with a perspective
// makes the picture a 3D game's whatever its depth holds: Unity can have left that flat by the present (alpha.15), and
// DLSS stays with such a game as before. Neither projection: the camera was not read, or is not Unity's.
// flat2d.7: behind a flat camera the answer is kept. The observer's pick moves between a game's targets, and each starts
// out unknown, so an answer per target switched DLSS on and off 12 times in four minutes (Hell Maiden). It takes a
// target's contents to change it: one that fills the picture makes it a 3D game's, and then it takes kNoSceneFrames
// frames in a row without a depth, or with an empty one, to go back. No answer is for good.
inline constexpr uint32_t kNoSceneFrames = 600;
class FlatPicture
{
public:
    // This frame's answer. `depth`: its depth was captured; `measurable`: which end of it is far is known, without which
    // its contents are never measured; `empty`, `full`: what those are (DepthContents).
    bool Update(bool depth, bool measurable, bool empty, bool full, bool orthographic, bool perspective) noexcept
    {
        if (perspective) {
            // A flat camera after this one starts from a 3D game, until its first frame without a scene.
            scene_ = true;
            proven_ = false;
            none_ = 0;
            return false;
        }
        if (!orthographic) return depth && empty;
        if (depth && full) scene_ = proven_ = true;
        if (depth && !empty) none_ = 0;
        else if (none_ < kNoSceneFrames) ++none_;
        if (none_ >= (proven_ ? kNoSceneFrames : 1u)) scene_ = proven_ = false;
        return !scene_ && (!depth || empty || measurable);
    }

private:
    uint32_t none_ = 0;     // frames in a row without a scene's depth
    bool scene_ = false;    // the answer kept: a 3D game's
    bool proven_ = false;   // on a full target's word
};

// What the depth is read as, and on whose word.
// Compare synchronized images against one pair of luma frames. The second
// image never feeds a generator until its own decoding has been verified.
// Per-game settings already identify the application. Within it scope a
// hint to the producer and format layout. Resolutions can vary every frame.
inline uint64_t ReadingSignature(uint32_t route, uint64_t pass, DXGI_FORMAT depth, bool sameGrid, bool offset) noexcept
{
    uint64_t key = (1469598103934665603ull ^ pass) * 1099511628211ull;
    key = (key ^ uint32_t(depth)) * 1099511628211ull;
    key = (key ^ ((uint32_t(sameGrid) << 1) | uint32_t(offset))) * 1099511628211ull;
    return (key & ((1ull << 59)-1)) | (uint64_t(pass != 0) << 59) | (uint64_t(route & 15u) << 60);
}
class ResourceAudit
{
    uint64_t depth_ = 0, againstDepth_ = 0, velocity_ = 0, againstVelocity_ = 0, layout_ = 0;
    uint32_t width_ = 0, height_ = 0, sideWins_ = 0, mainWins_ = 0, comparisons_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    Audit motion_;
    bool selected_ = false;
    uint64_t until_ = 0, last_ = 0;
    static double EdgeScore(const OrientSums& s) noexcept
    {
        if (s.edges[0] < kMinOrientEdges || s.edges[1] < kMinOrientEdges) return 0;
        const double a = double(s.steps[0]) / s.edges[0], b = double(s.steps[1]) / s.edges[1];
        // An unrelated edge map correlates roughly as well upside down.
        return std::fabs(a - b);
    }
public:
    uint64_t Depth(const AuditPair& main, const AuditPair& other) noexcept
    {
        if (!other.alternative || !main.depthKey || !other.depthKey || other.depthKey == main.depthKey) return 0;
        if (other.depthKey != depth_ || main.depthKey != againstDepth_) {
            sideWins_ = mainWins_ = comparisons_ = 0;
            depth_ = other.depthKey;
            againstDepth_ = main.depthKey;
        }
        const double active = EdgeScore(main.orient), alternative = EdgeScore(other.orient);
        if (active < 6.0 && alternative < 6.0) return 0;
        if (alternative > active * 1.5 + 3.0) ++sideWins_;
        if (active > alternative * 1.5 + 3.0) ++mainWins_;
        if (++comparisons_ < kMinAuditPairs) return 0;
        const auto key = sideWins_ >= 10 ? depth_ : mainWins_ >= 10 ? againstDepth_ : 0;
        sideWins_ = mainWins_ = comparisons_ = 0;
        return key;
    }
    uint64_t Motion(const Audit& current, const AuditPair& main, const AuditPair& other, uint64_t layout, uint64_t frame) noexcept
    {
        if (!other.alternative || !other.compared || !main.compared || !other.velocityKey || !main.velocityKey
            || main.velocityKey == other.velocityKey || !other.velocityWidth || !other.velocityHeight) return 0;
        // A proved runner-up can miss its promotion if the observer changes
        // view first. Expire the proposal so it can be measured again.
        const bool expired = (selected_ && frame > until_) || frame < last_ || frame - last_ > 64;
        last_ = frame;
        if (expired || velocity_ != other.velocityKey || againstVelocity_ != main.velocityKey || layout_ != layout
            || width_ != other.velocityWidth || height_ != other.velocityHeight || format_ != other.velocityFormat) {
            velocity_ = other.velocityKey;
            againstVelocity_ = main.velocityKey;
            width_ = other.velocityWidth;
            height_ = other.velocityHeight;
            format_ = other.velocityFormat;
            layout_ = layout;
            selected_ = false;
            Hypothesis hypotheses[kMaxHypotheses]{};
            const auto count = BuildHypotheses(format_,hypotheses);
            motion_.Start(count,hypotheses);
        }
        const auto verdict = motion_.Add(other);
        if (verdict == AuditState::eRejected) { motion_.Rest(); return 0; }
        if (selected_ || verdict != AuditState::eProven || motion_.NoDataShare() > 0.90
            || (current.Pairs() >= 4 && motion_.BestRatio() + 0.08 >= current.BestRatio())) return 0;
        selected_ = true;
        until_ = frame + 8;
        return velocity_;
    }
    bool Take(uint64_t key, uint32_t width, uint32_t height, DXGI_FORMAT format, uint64_t layout,
        uint64_t frame, Audit& out) noexcept
    {
        if (!selected_ || key != velocity_ || frame < last_ || frame > until_ || layout_ != layout || width != width_ || height != height_
            || format != format_ || motion_.State() != AuditState::eProven) return false;
        out = motion_;
        selected_ = false;
        return true;
    }
};

enum class FlipSource : uint32_t { eNone = 0, eSetting = 1, eVelocity = 2, eEdges = 3, eKept = 4 };
inline const char* FlipSourceName(FlipSource source) noexcept
{
    switch (source) {
    case FlipSource::eSetting: return "setting";
    case FlipSource::eVelocity: return "velocity";
    case FlipSource::eEdges: return "edges";
    case FlipSource::eKept: return "kept";
    default: return "none";
    }
}
struct FlipDecision
{
    bool flipped = false;
    FlipSource source = FlipSource::eNone;
};
// `velocityKnown`: Audit::FlipKnown() of the scene's velocity texture; `velocityFlipped`: its reading.
// `last`: what was decided the frame before. A game does not turn its scene over while it runs: when the picture
// said which way up it is and nothing says anything any more (the proof was lost, the game changed its velocity
// texture), that is kept (eKept) rather than the depth turned back for the frames it takes to find out again. What
// a setting said is not kept once the setting is back on auto.
inline FlipDecision DecideFlip(Flip setting, bool velocityKnown, bool velocityFlipped, Orient edges, FlipDecision last = {}) noexcept
{
    if (setting != Flip::eAuto) return {setting == Flip::eOn, FlipSource::eSetting};
    if (velocityKnown) return {velocityFlipped, FlipSource::eVelocity};
    if (edges != Orient::eUnknown) return {edges == Orient::eFlipped, FlipSource::eEdges};
    if (last.source == FlipSource::eVelocity || last.source == FlipSource::eEdges || last.source == FlipSource::eKept)
        return {last.flipped, FlipSource::eKept};
    return {};
}

// How often two consecutive frames are compared: every pair while learning, then one pair in this many frames.
inline constexpr uint32_t kWatchEveryFrames = 32;

// motionkeep.1: the render layouts one velocity texture has been seen in. A game's anti-aliasing pass may change shape
// from frame to frame around the same texture (Frostbite, Mirror's Edge Catalyst, 22 Dec: two shapes in turn, and each
// change threw the proof away, restarted DLSS and dropped the game's vectors for the picture's, about once a second).
// What the texture stores does not change with that, so the audit goes on. A layout new to the texture has every frame
// compared for a while: where the reading no longer fits, the watch drops it within a few pairs.
struct LayoutMemory
{
    static constexpr uint32_t kKept = 8;
    static constexpr uint64_t kRecheckFrames = 120;
    uint64_t seen[kKept]{};
    uint32_t next = 0;
    uint64_t recheckUntil = 0;

    // Whether the audit of a texture first seen in layout `from` goes on in `to`: the same texture, the same route
    // (ReadingSignature's upper bits).
    static bool Follows(bool sameTexture, uint64_t from, uint64_t to) noexcept
    {
        return sameTexture && from && to && (from >> 60) == (to >> 60);
    }
    bool Has(uint64_t layout) const noexcept
    {
        for (const uint64_t one : seen) if (layout && one == layout) return true;
        return false;
    }
    void Restart(uint64_t layout) noexcept
    {
        *this = LayoutMemory{};
        Add(layout);
    }
    // True for a layout this texture had not been seen in.
    bool Follow(uint64_t layout, uint64_t frame) noexcept
    {
        if (!layout || Has(layout)) return false;
        Add(layout);
        recheckUntil = frame + kRecheckFrames;
        return true;
    }
    bool Recheck(uint64_t frame) const noexcept { return frame < recheckUntil; }

private:
    void Add(uint64_t layout) noexcept { if (layout) seen[next++ % kKept] = layout; }
};

// motionkeep.1: whether a game whose camera the feed can read is known well enough to take what it left without a vector
// as the world, however near, on the frames whose camera is a fit as well (compose::Inputs::worldNear; the frames with
// the game's camera do already). `used`: frames composed with its camera; `distrusts`: rounds CameraTrust decided
// against it. A camera that is none is distrusted within a round of 60 votes and never gets there.
inline bool WorldNear(uint64_t used, uint32_t distrusts) noexcept
{
    return used >= 60 + uint64_t(distrusts) * 300;
}
// The audit's sample grid: one sample every this many pixels on each axis, in blocks of kAuditBlock x kAuditBlock
// samples per shader thread.
inline constexpr uint32_t kAuditStride = 4;
inline constexpr uint32_t kAuditBlock = 8;

// ---------------------------------------------------------------- what the menu and the log call the feed's state
enum class FeedState : uint32_t
{
    eOff = 0,          // not attached (the reason says why)
    eWatching = 1,     // attached, no scene depth yet
    eLearning = 2,     // depth found, generating on zero vectors while a velocity texture is audited
    eReady = 3,        // generating with proven vectors
    eDepthOnly = 4,    // generating without vectors of the game's: no velocity texture, or none that passed
    ePictureOnly = 5,  // generating without the scene's depth either (floor.1): none was found
};
inline const char* FeedStateName(FeedState state) noexcept
{
    switch (state) {
    case FeedState::eWatching: return "watching";
    case FeedState::eLearning: return "learning";
    case FeedState::eReady: return "ready";
    case FeedState::eDepthOnly: return "depth_only";
    case FeedState::ePictureOnly: return "picture_only";
    default: return "off";
    }
}
// ePicture (floor.1): no vectors of the game's; the camera's motion solved from the picture, zero where that fails.
enum class MotionSource : uint32_t { eNone = 0, eZero = 1, eVelocity = 2, ePicture = 3 };
// motionkeep.3: from the game's vectors to the picture camera or back over the same picture. Both keep the camera, the
// luma and its coarse level going (compose::Inputs::fillPicture), so nothing has to start again: a history dropped here
// was a frame without any motion at each change.
inline bool MotionHandover(MotionSource from, MotionSource to) noexcept
{
    const auto moves = [](MotionSource source) { return source == MotionSource::eVelocity || source == MotionSource::ePicture; };
    return moves(from) && moves(to);
}
// depthmiss.1: the scene's depth missed on one frame alone, in a game whose motion the picture camera gives. Whether the
// camera goes on, on the missed frame and on the one after it. Both used to start it over, and it took three more frames
// until a fit was back: SWORN's menu misses every fifth frame, and DLSS, which waits for the camera, ran on one in five.
// Nothing old is used for it. The missed frame only leaves its picture behind and solves nothing (compose::Inputs::
// depthMissed; DLSS is held there, DlssGate), and the frame after it is solved from its own depth and those two pictures.
// Anything else that changed, a second miss in a row, a cut, another target or another size starts over as before.
// `before`, `now`: live.cpp's word for where the inputs come from (bit 0 the depth, bits 1 and 2 the motion).
inline bool CameraThroughMiss(const GeneratorDepth::Step& step, uint32_t before, uint32_t now, bool cut, bool newTarget) noexcept
{
    return before && (before ^ now) == 1u && MotionSource((now >> 1) & 3u) == MotionSource::ePicture && !cut && !newTarget
        && step.bridge && !step.hold && !step.reset && step.missed == 1;
}
inline const char* MotionSourceName(MotionSource source) noexcept
{
    switch (source) {
    case MotionSource::eZero: return "zero";
    case MotionSource::eVelocity: return "velocity";
    case MotionSource::ePicture: return "picture";
    default: return "none";
    }
}

struct FeedInputs
{
    bool attached = false;
    bool depth = false;                 // the frame has scene depth (or the blank depth mode is on)
    bool candidate = false;             // a velocity candidate is being audited
    AuditState audit = AuditState::eLearning;
    MotionMode mode = MotionMode::eAuto;
    bool pictureOnly = false;           // [SceneFeed] PictureOnly: generate without the scene's depth
    bool pictureCamera = false;         // [SceneFeed] PictureCamera: the camera's motion from the picture, not zero vectors
};
struct FeedDecision
{
    FeedState state = FeedState::eOff;
    MotionSource motion = MotionSource::eNone;
    bool generate = false;
};
inline FeedDecision Decide(const FeedInputs& in) noexcept
{
    FeedDecision out;
    if (!in.attached) return out;
    // What stands in for vectors of the game's: the picture's own word on the camera, unless zero vectors are asked for.
    const MotionSource unproven = in.pictureCamera && in.mode == MotionMode::eAuto ? MotionSource::ePicture : MotionSource::eZero;
    if (!in.depth) {
        // No scene depth (floor.1): a generator can still work from the picture, a flat far plane and the camera's
        // motion. Proven vectors need the depth they were drawn with, so Motion=proven waits as before.
        if (!in.pictureOnly || in.mode == MotionMode::eProven) { out.state = FeedState::eWatching; return out; }
        out.state = FeedState::ePictureOnly;
        out.motion = unproven;
        out.generate = true;
        return out;
    }
    const bool proven = in.candidate && in.audit == AuditState::eProven && in.mode != MotionMode::eZero;
    if (proven) { out.state = FeedState::eReady; out.motion = MotionSource::eVelocity; out.generate = true; return out; }
    const bool learning = in.candidate && in.audit == AuditState::eLearning && in.mode != MotionMode::eZero;
    out.state = learning ? FeedState::eLearning : FeedState::eDepthOnly;
    if (in.mode == MotionMode::eProven) return out;   // waits for proof
    out.motion = unproven;
    out.generate = true;
    return out;
}

// ---------------------------------------------------------------- DLSS Super Resolution / DLAA on the finished frame
// The game has no upscaler, so there is no low-resolution scene colour to hand over: DLSS reads the image the game
// finished (its back buffer, or the bridge's copy of it) and writes the one that is presented. Same size in and out
// is DLAA; a smaller image in (a DirectX 11 game behind the bridge, set to a lower resolution than its window) is
// upscaling.
enum class DlssQuality : uint32_t { eNone = 0, eDlaa = 1, eQuality = 2, eBalanced = 3, ePerformance = 4, eUltraPerformance = 5 };
inline const char* DlssQualityName(DlssQuality quality) noexcept
{
    switch (quality) {
    case DlssQuality::eDlaa: return "dlaa";
    case DlssQuality::eQuality: return "quality";
    case DlssQuality::eBalanced: return "balanced";
    case DlssQuality::ePerformance: return "performance";
    case DlssQuality::eUltraPerformance: return "ultra_performance";
    default: return "none";
    }
}

// The mode whose scale is nearest the one the two sizes have (quality 0.667, balanced 0.58, performance 0.5, ultra
// performance 0.333 per axis; each mode accepts a range around its own). eNone: nothing to do with these sizes. DLSS
// never shrinks an image, and scales both axes alike.
inline DlssQuality DlssQualityFor(uint32_t renderWidth, uint32_t renderHeight, uint32_t outputWidth, uint32_t outputHeight) noexcept
{
    if (!renderWidth || !renderHeight || !outputWidth || !outputHeight) return DlssQuality::eNone;
    if (renderWidth > outputWidth || renderHeight > outputHeight) return DlssQuality::eNone;
    if (renderWidth == outputWidth && renderHeight == outputHeight) return DlssQuality::eDlaa;
    const double x = double(renderWidth) / double(outputWidth), y = double(renderHeight) / double(outputHeight);
    if (std::fabs(x - y) > 0.02 * std::max(x, y)) return DlssQuality::eNone;
    const double scale = std::min(x, y);
    if (scale >= 0.62) return DlssQuality::eQuality;
    if (scale >= 0.54) return DlssQuality::eBalanced;
    if (scale >= 0.42) return DlssQuality::ePerformance;
    if (scale >= 0.30) return DlssQuality::eUltraPerformance;
    return DlssQuality::eNone;
}

// ---------------------------------------------------------------- the DLSS mode the menu picks ([SceneFeed] DlssMode)
// A game with no upscaler has no DLSS setting either. Behind the DirectX 11 bridge the presentation chain has the
// window's size whatever the game renders at, so the mode is the game's resolution: the feed asks the game for the
// mode's share of its window where it knows how (a Unity game: Screen.SetResolution on its main thread,
// scene_feed/unity_screen.h), and DLSS upscales what it renders back to the window. A DirectX 12 game presents at
// its own size: DLAA only.
static_assert(uint32_t(DlssMode::eDlaa) == uint32_t(DlssQuality::eDlaa)
    && uint32_t(DlssMode::eUltraPerformance) == uint32_t(DlssQuality::eUltraPerformance));
// Per axis: DLAA 1, Quality 2/3, Balanced 0.58, Performance 1/2, Ultra Performance 1/3 (eGame: 0).
inline double DlssModeScale(DlssMode mode) noexcept
{
    switch (mode) {
    case DlssMode::eDlaa: return 1.0;
    case DlssMode::eQuality: return 2.0 / 3.0;
    case DlssMode::eBalanced: return 0.58;
    case DlssMode::ePerformance: return 0.5;
    case DlssMode::eUltraPerformance: return 1.0 / 3.0;
    default: return 0.0;
    }
}
// The game's size for `mode` in a window of outputWidth x outputHeight, each axis rounded to whole pixels: a
// 3840x2160 window takes 2560x1440, 2227x1253, 1920x1080 or 1280x720, which DlssQualityFor names as the mode again.
// optiupscale.3: the same for any per-axis scale (OptiScaler's menu ratio, 1 / ratio).
inline bool ScaleSize(double scale, uint32_t outputWidth, uint32_t outputHeight, uint32_t& width, uint32_t& height) noexcept
{
    width = height = 0;
    if (!(scale > 0.0) || !outputWidth || !outputHeight) return false;
    width = std::max(1u, uint32_t(std::lround(double(outputWidth) * scale)));
    height = std::max(1u, uint32_t(std::lround(double(outputHeight) * scale)));
    return true;
}
inline bool DlssModeSize(DlssMode mode, uint32_t outputWidth, uint32_t outputHeight, uint32_t& width, uint32_t& height) noexcept
{
    return ScaleSize(DlssModeScale(mode), outputWidth, outputHeight, width, height);
}

// optiupscale.3: on OptiScaler's route the ratio its menu asks for (output / render per axis: its Upscale Ratio
// Override, else its quality ratios) sets the render size, and no setting of ours is needed: 1 (OptiScaler's default) is
// DLAA. Kept to what DLSS's modes cover (DlssQualityFor names a mode for every scale from 1/3 to 1), and taken only once
// it has held for kRatioSettleMs: a slider dragged from 1 to 3 would otherwise ask the game for each size it passes.
inline constexpr double kRatioMin = 1.0, kRatioMax = 3.0;
inline constexpr uint64_t kRatioSettleMs = 500;
inline double ClampRatio(double ratio) noexcept
{
    if (!(ratio >= kRatioMin)) return kRatioMin;   // also NaN
    return ratio > kRatioMax ? kRatioMax : ratio;
}
// A fixed plug-in pick applies only to this feed. Auto preserves the host's global and per-quality
// overrides, including the quality selected by DlssMode in older settings files.
inline const wchar_t* OptiDlssModeKey(DlssMode mode) noexcept
{
    return mode == DlssMode::eGame ? L"auto" : DlssModeKey(mode);
}
template<class ReadRatio>
inline double OptiDlssRatio(const Settings& settings, ReadRatio readRatio) noexcept
{
    const double scale = DlssModeScale(settings.optiDlssMode);
    // gameprofile.6: only a mode the file names; the feed's default is not the host's.
    return scale > 0.0 ? 1.0 / scale : readRatio(settings.namedDlssMode);
}
// The mode a per-axis scale stands for: DLAA at 1, else the one DlssQualityFor names for that scale.
inline DlssMode DlssModeForScale(double scale) noexcept
{
    if (scale >= 0.999) return DlssMode::eDlaa;
    if (scale >= 0.62) return DlssMode::eQuality;
    if (scale >= 0.54) return DlssMode::eBalanced;
    if (scale >= 0.42) return DlssMode::ePerformance;
    return DlssMode::eUltraPerformance;
}
class RatioSettle
{
public:
    // The ratio to work to at `nowMs`, given the one asked for now. The first is taken at once.
    double Update(double ratio, uint64_t nowMs) noexcept
    {
        ratio = ClampRatio(ratio);
        if (!taken_) {
            taken_ = candidate_ = ratio;
            sinceMs_ = nowMs;
            return taken_;
        }
        if (ratio != candidate_) {
            candidate_ = ratio;
            sinceMs_ = nowMs;
        } else if (candidate_ != taken_ && nowMs >= sinceMs_ && nowMs - sinceMs_ >= kRatioSettleMs) {
            taken_ = candidate_;
        }
        return taken_;
    }
    double Taken() const noexcept { return taken_; }   // 0 before the first Update
    void Reset() noexcept { *this = RatioSettle{}; }
private:
    double taken_ = 0.0, candidate_ = 0.0;
    uint64_t sinceMs_ = 0;
};

// A Present1 rectangle is in the game's buffer coordinates. Adjacent dirty rectangles
// must keep the same shared edge in the output and cover exactly the pixels we write.
struct PresentGeometry
{
    uint32_t width, height, outputWidth, outputHeight;

    static constexpr int32_t Edge(int64_t value, uint32_t from, uint32_t to) noexcept
    {
        return int32_t((value * to + from / 2) / from);
    }

    template<class Rect>
    constexpr bool Map(const Rect& source, Rect& mapped) const noexcept
    {
        if (!width || !height || outputWidth < width || outputHeight < height ||
            outputWidth > INT32_MAX || outputHeight > INT32_MAX ||
            source.left < 0 || source.top < 0 || source.right <= source.left || source.bottom <= source.top ||
            uint32_t(source.right) > width || uint32_t(source.bottom) > height) return false;
        mapped = { Edge(source.left, width, outputWidth), Edge(source.top, height, outputHeight),
                   Edge(source.right, width, outputWidth), Edge(source.bottom, height, outputHeight) };
        return true;
    }

    template<class Rect, class Point>
    constexpr bool Scroll(const Rect& area, const Point& delta, Rect& mapped, Point& offset) const noexcept
    {
        if (!Map(area, mapped)) return false;
        const int64_t x = int64_t(area.left) - delta.x, y = int64_t(area.top) - delta.y;
        if (x < 0 || y < 0 || int64_t(area.right) - delta.x > width || int64_t(area.bottom) - delta.y > height)
            return false;
        // Anchor at the previous frame's origin, keeping the far edge inside the output
        // when fractional scaling rounds the source and destination differently.
        offset.x = std::max<int32_t>(mapped.left - Edge(x, width, outputWidth), mapped.right - int32_t(outputWidth));
        offset.y = std::max<int32_t>(mapped.top - Edge(y, height, outputHeight), mapped.bottom - int32_t(outputHeight));
        return true;
    }
};

// ResizeBuffers1 rotates through the queues supplied for the back buffers. All work that
// uses the creation queue requires every presentation to stay on that queue and its node.
// count is the effective buffer count, including DXGI's zero-count (keep current) case.
template<class Matches>
inline bool KeepsPresentationQueue(uint32_t count, uint32_t limit, const uint32_t* masks, bool queues, Matches matches) noexcept
{
    if (!queues) return !masks;
    if (!count || count > limit) return false;
    for (uint32_t i = 0; i < count; ++i) {
        if ((masks && masks[i] > 1) || !matches(i)) return false;
    }
    return true;
}

// d3d12dlss.1: what a DirectX 12 game's chain on the DLSS-G seat presents at. A game in fullscreen set to a smaller size
// than its display, at a share DLSS upscales from (a mode DlssQualityFor names, not DLAA), renders into buffers of its
// own size while the presentation chain, the display's mode and the window keep the display's size; DLSS upscales the
// game's frame to it (stretched until DLSS runs). `allowed`: [SceneFeed] ScaleOutput, DLSS carried by the seat, and a
// game window in fullscreen. Otherwise the chain is the game's size, as before.
struct OutputPlan
{
    uint32_t width = 0, height = 0;   // the presentation chain's size
    bool scaled = false;              // larger than the game's
};
inline OutputPlan PlanOutput(bool allowed, uint32_t gameWidth, uint32_t gameHeight, uint32_t displayWidth,
    uint32_t displayHeight) noexcept
{
    const DlssQuality quality = DlssQualityFor(gameWidth, gameHeight, displayWidth, displayHeight);
    if (!allowed || quality == DlssQuality::eNone || quality == DlssQuality::eDlaa) return {gameWidth, gameHeight, false};
    return {displayWidth, displayHeight, true};
}

// fromsoftres.5: the WM_SIZE a game in fullscreen is owed after its ResizeTarget. A display mode change resizes the
// window, and some engines resize their buffers on that message alone: Elden Ring's ResizeTarget is followed by
// ResizeBuffers only when the full-screen state changed, else its window procedure notes WM_SIZE and the next update
// resizes (eldenring.exe 2.7.2.0: 0x1419F0DD0, 0x140E93160, 0x140E95450). Where the display keeps its size (PlanOutput)
// the window keeps its too and no message comes: the engine took 1280x720 and went on rendering 3840x2160 (22 Dec 2026).
// Due when the window did not change and the game's buffers have another size than it asked for. A size is told again at
// most kTimes times, kAgainMs apart, until the buffers have it: a game that calls ResizeTarget from its WM_SIZE handler
// is not kept going round.
struct SizeNotice
{
    static constexpr uint32_t kTimes = 3;
    static constexpr uint64_t kAgainMs = 1000;
    uint32_t width = 0, height = 0, times = 0;
    uint64_t at = 0;

    bool Due(uint32_t askedWidth, uint32_t askedHeight, uint32_t gameWidth, uint32_t gameHeight, bool windowChanged,
        uint64_t now) noexcept
    {
        if (!askedWidth || !askedHeight || !gameWidth || !gameHeight) return false;
        if (askedWidth == gameWidth && askedHeight == gameHeight) {
            *this = {};
            return false;
        }
        if (windowChanged) return false;   // the window has its own message
        if (askedWidth != width || askedHeight != height) *this = {askedWidth, askedHeight, 0, 0};
        if (times >= kTimes || (times && now - at < kAgainMs)) return false;
        ++times;
        at = now;
        return true;
    }
    // The game's buffers were resized: a size told and taken is told anew the next time.
    void Followed(uint32_t gameWidth, uint32_t gameHeight) noexcept
    {
        if (gameWidth == width && gameHeight == height) *this = {};
    }
};

struct ResolutionInputs
{
    DlssMode mode = DlssMode::eGame;
    // optiupscale.3: the per-axis scale `mode`'s size is taken at, where it is not the mode's own (OptiScaler's menu
    // ratio, 1 / ratio); 0 for the mode's own.
    double scale = 0.0;
    bool bridged = false;          // a DirectX 11 game behind the bridge
    // d3d12dlss.1: a DirectX 12 game's chain that presents at its display's size when the game renders smaller
    // (PlanOutput): the window's size is what is presented, as behind the bridge.
    bool scaledOutput = false;
    bool atWindow = false;         // the presentation chain has the window's size (else the game's would shrink again)
    bool dlss = false;             // DLSS is switched on and the seat's Streamline carries it
    bool engine = false;           // the feed knows how to ask this game for a resolution (a Unity scripting runtime)
    // An Unreal Engine 4 game (alpha.29): it renders at the mode's size through its screen percentage; its window and
    // output stay as they are. `unrealControl` (alpha.30): the mod sets that percentage in the engine itself
    // (unreal_cvars.h); else the player sets it. Its size counts as the mode's within two pixels (the engine rounds
    // its view up, the mode's size is rounded to the nearest).
    bool unreal = false;
    bool unrealControl = false;
    bool urp = false;               // Unity URP truncates camera pixels after a single-precision scale
    bool busy = false;             // an ask is on its way to the game's main thread
    uint32_t gameWidth = 0, gameHeight = 0;       // what the game renders at now
    uint32_t windowWidth = 0, windowHeight = 0;   // the window's client area, which is what is presented
    DlssMode askedMode = DlssMode::eGame;         // the mode and size last asked for (or found the game at)
    uint32_t askedWidth = 0, askedHeight = 0;
    bool reached = false;                         // the game has been at that size since
    uint32_t asks = 0;                            // asks made for that mode and size
    // DLSS can run: the motion vectors it needs are proven (or it is told to run without them). Until then the game is
    // kept at its window's size (DLAA's), asked back to it if it is smaller: a game asked down to the picked mode
    // before the proof showed its main menu, text and all, at that low size until the proof came (alpha.14 in
    // Subnautica, 14 Nov: 1280x720 for 20 s). The proof carries over the change of size (Audit::Carry).
    // An Unreal game whose screen percentage the mod sets (unrealControl) stays at the mode's size meanwhile (alpha.32):
    // Unreal upsamples its smaller scene itself in its anti-aliasing pass, interface at the output's size, until DLSS
    // takes that pass's place again. Sent back to 100 % each time the vectors were proven again, Fallen Order's picture
    // changed size for a second or two every few minutes (alpha.31).
    bool ready = true;
    // fromsoftres.3: an engine that takes only sizes from its own list for the active screen mode (FromSoftware's CS
    // engine, fromsoft_screen.h ListedSizes): `listedCount` sizes, width and height in turn. The mode's size is then
    // the listed one ListedModeSize picks. None: the mode's size, as for every other engine.
    const uint32_t* listed = nullptr;
    uint32_t listedCount = 0;
};

// fromsoftres.3: the size for `mode` an engine that checks every asked size against its own list will take. FromSoftware's
// CS engine puts the desktop's size back over any size its list for the screen mode does not hold, without a word
// (Elden Ring, 6 Dec 2026: 2560x1440 and 1280x720 asked in full screen, nothing changed). Of the listed sizes that fit
// the window and DLSS upscales from (DlssQualityFor names a mode, not DLAA): the one DLSS names as `mode` before one
// it names otherwise, the window's shape (within 0.1 %) before another, then the scale nearest the mode's. DLAA takes
// the window's size only. True: a listed size was taken (`width` x `height`); false: none fits, and they are the mode's
// size (DlssModeSize), which the engine is then asked for as before.
inline bool ListedModeSize(DlssMode mode, uint32_t outputWidth, uint32_t outputHeight, const uint32_t* listed,
    uint32_t count, uint32_t& width, uint32_t& height) noexcept
{
    if (!DlssModeSize(mode, outputWidth, outputHeight, width, height)) return false;
    if (!listed || !count) return false;
    if (mode == DlssMode::eDlaa) {
        for (uint32_t index = 0; index < count; ++index)
            if (listed[2 * index] == width && listed[2 * index + 1] == height) return true;
        return false;
    }
    const DlssQuality wanted = DlssQuality(uint32_t(mode));
    const double modeScale = DlssModeScale(mode);
    const double shape = double(outputWidth) / double(outputHeight);
    bool found = false;
    bool bestOther = false, bestSkewed = false;
    double bestDistance = 0.0;
    for (uint32_t index = 0; index < count; ++index) {
        const uint32_t w = listed[2 * index], h = listed[2 * index + 1];
        const DlssQuality quality = DlssQualityFor(w, h, outputWidth, outputHeight);
        if (quality == DlssQuality::eNone || quality == DlssQuality::eDlaa) continue;
        const bool other = quality != wanted;
        const bool skewed = std::fabs(double(w) / double(h) - shape) > 0.001 * shape;
        const double scale = std::min(double(w) / double(outputWidth), double(h) / double(outputHeight));
        const double distance = std::fabs(std::log(scale / modeScale));
        const bool better = !found || (other != bestOther ? !other
            : skewed != bestSkewed ? !skewed : distance < bestDistance);
        if (!better) continue;
        found = true;
        bestOther = other;
        bestSkewed = skewed;
        bestDistance = distance;
        width = w;
        height = h;
    }
    return found;   // none found: `width` x `height` are still the mode's size
}
// floor.2: whether the menu's mode may take its size (ResolutionInputs::ready). Proven vectors, or vectors not asked
// for; and for kRelearnHoldFrames after a proof of this chain was lost (Audit::Held, learning again), so that a loss
// the picture takes back within a second does not send the game to its window's size and down again (Subnautica,
// 5 Dec 2026: Ultra Performance, 1280x720 -> 3840x2160 -> 1280x720 within 0.2 s, and DLSS off for 3 s after it).
inline constexpr uint64_t kRelearnHoldFrames = 600;
inline bool ResolutionReady(bool anyMotion, AuditState state, bool held, uint64_t framesSinceLoss) noexcept
{
    if (anyMotion || state == AuditState::eProven) return true;
    return state == AuditState::eLearning && held && framesSinceLoss < kRelearnHoldFrames;
}

struct ResolutionStep
{
    bool ask = false;
    uint32_t width = 0, height = 0;   // the mode's size in this window (0 for eGame)
    DlssMode mode = DlssMode::eGame;  // the mode that size is for: the picked one, or DLAA's while not `ready`
    const char* why = "";             // where it stands (a diagnostic code, also when `ask`)
};
// Asks for one mode and window size, at most this many times. The menu decides: a game that leaves the mode's size
// after it was there (it applied its own saved resolution on loading a save, or the player changed it in the
// game's options) is asked again; a game that keeps changing back is left alone after the last ask ("gave_up").
inline constexpr uint32_t kResolutionAsks = 3;

inline bool SceneSize(const ResolutionInputs& in, double scale, uint32_t& w, uint32_t& h) noexcept
{
    if (!in.urp) return ScaleSize(scale, in.windowWidth, in.windowHeight, w, h);
    w = h = 0;
    if (!(scale > 0 && scale <= 1) || !in.windowWidth || !in.windowHeight) return false;
    // UniversalRenderPipelineCore.CameraData.scaledWidth / scaledHeight (e.g. 2160 * .58 -> 1252).
    w = std::max(1u, uint32_t(float(in.windowWidth) * float(scale)));
    h = std::max(1u, uint32_t(float(in.windowHeight) * float(scale)));
    return true;
}

// urpdirect.1: what a game on Unity's Universal Render Pipeline is asked for (unity_screen.h UrpTarget). `scale` is the
// camera scale of the picked mode; 0 asks for URP's own motion vectors alone and leaves the game's scale and Screen as
// they are (frame generation without DLSS, or the game's own resolution). Through V1.8.0 only OptiScaler's DirectX 11
// route asked for either. Behind the bridge the game's Screen was made smaller instead, which Unity stretches over its
// swap chain itself: DLSS was handed the window-sized picture with the smaller depth and refused it ("depth_size"), and
// the vectors were the picture camera's, which smear whatever moves of itself.
struct UrpPlan
{
    bool ask = false;
    double scale = 0.0;
};
inline UrpPlan PlanUrp(const ResolutionInputs& in, const ResolutionStep& step) noexcept
{
    UrpPlan out;
    if (!in.windowWidth || !in.windowHeight) return out;
    out.ask = true;
    if (!in.engine || !in.dlss || !in.atWindow || !step.width || !step.height) return out;
    const double scale = step.mode == in.mode && in.scale > 0.0 ? in.scale : DlssModeScale(step.mode);
    if (scale > 0.0 && scale <= 1.0) out.scale = scale;
    return out;
}

// indiefix.2: a URP game that draws its scene into a picture of its own, at a size of its own, and stretches that over the
// window itself (Grunn: 1535x863 in a 2560x1440 window). The pipeline's scale is no part of that size: read back as asked,
// it leaves the scene at another one than it should give. Nothing is asked of such a game any more; its own scale comes
// back, and DLSS takes the picture where the game stretches it.
struct OwnScene
{
    static constexpr uint32_t kMismatches = 120, kSteady = 30;
    uint32_t windowWidth = 0, windowHeight = 0, width = 0, height = 0, mismatches = 0, steady = 0;
    bool on = false;

    // Once a frame. `verified`: the pipeline and the Screen are as asked, which should draw the scene at wanted x wanted.
    // game: the size of this frame's depth (0: none).
    void Update(bool active, bool verified, uint32_t wantedWidth, uint32_t wantedHeight, uint32_t gameWidth, uint32_t gameHeight,
        uint32_t windowW, uint32_t windowH) noexcept
    {
        if (!active || windowW != windowWidth || windowH != windowHeight) {
            *this = {};
            windowWidth = windowW;
            windowHeight = windowH;
            if (!active) return;
        }
        if (!gameWidth || !gameHeight) return;
        if (!on) {
            const auto near2 = [](uint32_t a, uint32_t b) { return a <= b + 2 && b <= a + 2; };
            if (!verified) return;
            mismatches = near2(gameWidth, wantedWidth) && near2(gameHeight, wantedHeight) ? 0 : mismatches + 1;
            on = mismatches >= kMismatches;
            return;
        }
        if (gameWidth != width || gameHeight != height) {
            width = gameWidth;
            height = gameHeight;
            steady = 0;
        }
        if (steady < kSteady) ++steady;
        // The game's own setting reached the window's size: the ordinary way is tried again.
        else if (width >= windowWidth && height >= windowHeight) *this = {windowW, windowH};
    }
    // Its size is one DLSS can bring to the window's: smaller, no less than a third, and of the window's shape.
    bool Ready() const noexcept
    {
        return on && steady >= kSteady && width < windowWidth && height < windowHeight && uint64_t(width) * 3 >= windowWidth
            && uint64_t(height) * 3 >= windowHeight
            && std::fabs(double(width) * double(windowHeight) / double(windowWidth) - double(height)) <= 1.5;
    }
};

// A depth-sized render viewport is not proof that the corresponding color
// ever arrived. Only undo a reduction we asked for. Latch the fallback on
// this selection until the requested scale or output changes.
struct ScaleRecovery
{
    static constexpr uint32_t kMissingFrames = 60;
    uint32_t width = 0, height = 0, outputWidth = 0, outputHeight = 0;
    uint32_t misses = 0;
    bool owned = false, blocked = false;

    void Observe(const ResolutionInputs& in, bool active, bool missing) noexcept
    {
        uint32_t w = 0, h = 0;
        const double scale = in.scale > 0 ? in.scale : DlssModeScale(in.mode);
        if (!active || !in.dlss || !in.engine || !in.atWindow || scale <= 0 || scale >= 1
            || !SceneSize(in, scale, w, h)) {
            *this = {};
            return;
        }
        if (w != width || h != height || outputWidth != in.windowWidth || outputHeight != in.windowHeight)
            *this = {w, h, in.windowWidth, in.windowHeight};
        if (blocked) return;
        if (!owned || !missing || in.gameWidth != width || in.gameHeight != height) misses = 0;
        else if (++misses >= kMissingFrames) blocked = true;
    }
};

// What to do this frame. One that never reaches the size it was asked for is not asked again ("asked") until the
// menu or the window changes.
inline ResolutionStep PlanResolution(const ResolutionInputs& in) noexcept
{
    ResolutionStep out;
    if (in.mode == DlssMode::eGame) { out.why = "game_decides"; return out; }
    if (!in.bridged && !in.scaledOutput) { out.why = "d3d12_dlaa_only"; return out; }
    if (!in.dlss) { out.why = "dlss_off"; return out; }
    if (!in.atWindow) { out.why = "not_at_window"; return out; }
    out.mode = in.ready || in.unrealControl ? in.mode : DlssMode::eDlaa;
    const double scale = out.mode == in.mode && in.scale > 0.0 ? in.scale : DlssModeScale(out.mode);
    if (!SceneSize(in, scale, out.width, out.height)) { out.why = "no_window"; return out; }
    // fromsoftres.3: the listed size the engine will take for the mode.
    if (in.listedCount) ListedModeSize(out.mode, in.windowWidth, in.windowHeight, in.listed, in.listedCount, out.width, out.height);
    const uint32_t slack = in.unreal ? 2u : 0u;
    const auto within = [slack](uint32_t a, uint32_t b) { return a + slack >= b && b + slack >= a; };
    if (within(in.gameWidth, out.width) && within(in.gameHeight, out.height)) {
        out.why = in.ready || in.mode == DlssMode::eDlaa ? "at_mode" : "waiting_for_motion";
        return out;
    }
    if (!in.engine) {
        out.why = in.unreal ? (in.unrealControl ? "asking" : "screen_percentage") : "game_sets_resolution";
        return out;
    }
    if (in.busy) { out.why = "asking"; return out; }
    const bool same = in.askedMode == out.mode && in.askedWidth == out.width && in.askedHeight == out.height;
    if (same && !in.reached) { out.why = "asked"; return out; }
    if (same && in.asks >= kResolutionAsks) { out.why = "gave_up"; return out; }
    out.ask = true;
    out.why = "asking";
    return out;
}

// The scene event (V1.8 alpha.4, unity_screen.h): a command buffer on the game's main camera that calls the feed when
// the scene is finished and the interface not yet drawn, so DLSS sees the scene alone and the interface is drawn at
// the window's size. Wanted while the menu's mode is one of DLSS's own in a game the feed can ask (a Unity game behind
// the bridge, DLSS carried by the seat). Asked for again when no event has come for `waitMs` since the later of the
// last event and the last ask (a scene loaded a new main camera, the game took the buffer off, or there was no main
// camera yet); the wait doubles after each ask that brought none, from kSceneAskMs up to kSceneAskMaxMs, and starts
// again at kSceneAskMs once events come (NextSceneWait).
inline constexpr uint64_t kSceneAskMs = 2000;
inline constexpr uint64_t kSceneAskMaxMs = 8000;   // a game left in a menu with no main camera is looked at this often

// optiinput.6: Unity is asked to change its main camera (the scene event's command buffer, the motion vectors) only once
// the game has presented steadily for kUnitySteadyMs. A frame later than kPaceHitchFactor times the usual interval
// (at least kPaceHitchMinMs) starts the count again. The Forest, 6 Dec: quitting brought a new main camera with frames
// already at 83 ms against 17; the feed put its buffer on that camera and turned its motion vectors on, and Unity
// crashed 2.6 s later in its own teardown (TheForest.exe+0x82B3E2, a manager already gone). A loading screen or a
// quit stops or stretches the frames, so a camera met there is left alone; one that stays gets the change after it.
inline constexpr uint64_t kUnitySteadyMs = 2000;
inline constexpr double kPaceHitchFactor = 3.0;
inline constexpr uint64_t kPaceHitchMinMs = 50;
class PresentPace
{
public:
    // One present at `nowMs`.
    void Present(uint64_t nowMs) noexcept
    {
        if (!lastMs_ || nowMs < lastMs_) {
            lastMs_ = steadySinceMs_ = nowMs;
            usualMs_ = 0.0;
            return;
        }
        const double interval = double(nowMs - lastMs_);
        lastMs_ = nowMs;
        const double limit = (std::max)(double(kPaceHitchMinMs), kPaceHitchFactor * usualMs_);
        if (usualMs_ > 0.0 && interval > limit) {
            steadySinceMs_ = nowMs;   // a hitch: the usual interval is left as it was
            return;
        }
        usualMs_ = usualMs_ > 0.0 ? usualMs_ * 0.9 + interval * 0.1 : interval;
    }
    // How long the game has presented steadily up to `nowMs`; 0 before the first present, and once a present is
    // overdue (no present for longer than a hitch).
    uint64_t SteadyMs(uint64_t nowMs) const noexcept
    {
        if (!lastMs_ || nowMs < steadySinceMs_) return 0;
        const double limit = (std::max)(double(kPaceHitchMinMs), kPaceHitchFactor * usualMs_);
        if (double(nowMs - lastMs_) > limit) return 0;
        return nowMs - steadySinceMs_;
    }
    double UsualMs() const noexcept { return usualMs_; }
private:
    uint64_t lastMs_ = 0, steadySinceMs_ = 0;
    double usualMs_ = 0.0;
};
struct SceneEventInputs
{
    bool wanted = false;
    bool asked = false;             // asked on, and not asked off since
    bool busy = false;              // an ask is on its way to the game's main thread
    uint64_t nowMs = 0, lastEventMs = 0, lastAskMs = 0, waitMs = kSceneAskMs;
    // optiinput.6: how long the game has presented steadily (PresentPace); an ask on waits for kUnitySteadyMs of it.
    // Asking off is never held.
    uint64_t steadyMs = kUnitySteadyMs;
};
enum class SceneEventStep : uint32_t { eNothing = 0, eOn = 1, eOff = 2 };
inline SceneEventStep PlanSceneEvent(const SceneEventInputs& in) noexcept
{
    if (in.busy) return SceneEventStep::eNothing;
    if (!in.wanted) return in.asked ? SceneEventStep::eOff : SceneEventStep::eNothing;
    if (in.steadyMs < kUnitySteadyMs) return SceneEventStep::eNothing;
    if (!in.asked) return SceneEventStep::eOn;
    const uint64_t since = (std::max)(in.lastEventMs, in.lastAskMs);
    return in.nowMs >= since && in.nowMs - since >= in.waitMs ? SceneEventStep::eOn : SceneEventStep::eNothing;
}
// The wait before the next ask, after an ask (`events`: events came since the one before).
inline uint64_t NextSceneWait(uint64_t waitMs, bool events) noexcept
{
    if (events || waitMs < kSceneAskMs) return kSceneAskMs;
    return (std::min)(waitMs * 2, kSceneAskMaxMs);
}

// The game's own screen texture, while DLSS upscales at the scene event (live_d3d11.h OpenRedirect; screenrole.1): the
// smaller texture the game stretches over the back buffer at the end. Known by that part, from the windows before: the
// texture the first draw into the back buffer read. It was the first texture of the camera's size bound after the scene
// before, which in Jalopy (Unity 2017.4) is an image effect's scratch texture (22 Dec: a black screen).
//   A game that takes a fresh texture for it every frame is followed by its place instead: how many binds of textures of
// the camera's size came before its first.
struct ScreenTexture
{
    static constexpr uint32_t kWindows = 2;        // windows in a row that have to agree
    static constexpr uint32_t kRestWindows = 120;  // windows left alone after one that lost what the game drew there

    uint64_t serial = 0;                           // the last window's (0 none)
    uint32_t bind = 0;
    uint32_t sameTexture = 0, sameBind = 0;        // windows in a row with that texture, and with that place
    uint32_t rest = 0;

    // Whether the texture `id`, first bound in this window after `at` binds of textures of its size, is the screen's.
    bool Is(uint64_t id, uint32_t at) const noexcept
    {
        if (!id || rest) return false;
        if (sameTexture >= kWindows) return id == serial;
        return sameBind >= kWindows && at == bind;
    }
    // A window closed: the texture its stretch read (0: no draw into the back buffer read one of that size).
    void Shown(uint64_t id, uint32_t at) noexcept
    {
        const uint32_t left = rest ? rest - 1 : 0;
        if (!id) *this = ScreenTexture{};
        else {
            sameTexture = id == serial ? (std::min)(sameTexture + 1, kWindows) : 1;
            sameBind = sameBind && at == bind ? (std::min)(sameBind + 1, kWindows) : 1;
            serial = id;
            bind = at;
        }
        rest = left;
    }
    // A window that had taken the screen's draws lost them (it closed early, or a read of them could not be given ours).
    void Lost() noexcept
    {
        *this = ScreenTexture{};
        rest = kRestWindows;
    }
};

// Whether DLSS at the scene event reaches the screen (floor.2). DLSS's image of the camera's scene reaches it only when
// the game goes on to read the camera's image (live_d3d11.h OpenRedirect); a camera whose image the game does not use
// that way misses every frame. After kSceneUnshownLimit misses in a row the scene event is given up and DLSS runs on
// the finished frame, interface and all. It is tried again:
//   - when the menu's DLSS mode changes (a fresh start: the full limit again);
//   - when the scene event is put on another camera (a scene loaded a new main camera; `camera` counts them), at once;
//   - after kSceneRetryFrames presented frames, twice as many after each retry that missed too, up to kSceneRetryFramesMax.
// A retry is given up after kSceneRetryUnshown misses in a row. Subnautica, 5 Dec 2026 (and alpha.18, 24 Nov): the
// scene event started on the main menu's camera, missed 120 frames there, and was given up for DLAA for the whole run;
// the game's own camera, a scene later, would have worked (it did once the mode was changed and back).
inline constexpr uint32_t kSceneUnshownLimit = 120;
inline constexpr uint32_t kSceneRetryUnshown = 30;
inline constexpr uint32_t kSceneRetryFrames = 600;
inline constexpr uint32_t kSceneRetryFramesMax = 9600;
class SceneGiveUp
{
public:
    // A scene event whose DLSS ran: its image reached the screen or not, with the menu's mode and the camera count.
    // True when this miss gives the scene event up.
    bool Shown(bool shown, DlssMode mode, uint64_t camera) noexcept
    {
        if (shown) {
            unshown_ = 0;
            if (retrying_) {
                retrying_ = false;
                wait_ = kSceneRetryFrames;
            }
            return false;
        }
        if (++unshown_ < (retrying_ ? kSceneRetryUnshown : kSceneUnshownLimit)) return false;
        if (retrying_) wait_ = (std::min)(wait_ * 2, kSceneRetryFramesMax);
        off_ = true;
        retrying_ = false;
        unshown_ = 0;
        waited_ = 0;
        mode_ = mode;
        camera_ = camera;
        ++givenUp_;
        return true;
    }
    // Once per presented frame while given up. Returns why it is tried again from the next scene event ("mode",
    // "camera", "wait"), or nullptr while it stays given up.
    const char* Retry(DlssMode mode, uint64_t camera) noexcept
    {
        if (!off_) return nullptr;
        const char* why = nullptr;
        const bool fresh = mode != mode_;
        if (fresh) {
            why = "mode";
            wait_ = kSceneRetryFrames;
        } else if (camera != camera_) why = "camera";
        else if (++waited_ >= wait_) why = "wait";
        if (!why) return nullptr;
        off_ = false;
        unshown_ = 0;
        retrying_ = !fresh;
        ++retries_;
        return why;
    }
    bool Off() const noexcept { return off_; }
    bool Retrying() const noexcept { return retrying_; }
    uint32_t Unshown() const noexcept { return unshown_; }
    uint32_t Wait() const noexcept { return wait_; }
    uint32_t GivenUp() const noexcept { return givenUp_; }
    uint32_t Retries() const noexcept { return retries_; }

private:
    bool off_ = false, retrying_ = false;
    uint32_t unshown_ = 0, waited_ = 0, wait_ = kSceneRetryFrames, givenUp_ = 0, retries_ = 0;
    DlssMode mode_ = DlssMode::eGame;
    uint64_t camera_ = 0;
};

// Sub-pixel jitter. No game without an upscaler jitters its camera, so the observers move the game's viewport instead
// (live_d3d12.h, live_d3d11.h SetJitter): the scene is rasterised a fraction of a pixel away, which is what a
// jittered projection does. The sequence is the one upscalers document: Halton(2, 3), centred on the pixel, with
// more phases the larger the upscale.
inline float Halton(uint32_t index, uint32_t base) noexcept
{
    float result = 0.0f, fraction = 1.0f;
    while (index && base > 1) {
        fraction /= float(base);
        result += fraction * float(index % base);
        index /= base;
    }
    return result;
}
inline uint32_t JitterPhases(uint32_t renderWidth, uint32_t outputWidth) noexcept
{
    if (!renderWidth || !outputWidth) return 8;
    const double ratio = double(outputWidth) / double(renderWidth);
    const double phases = std::ceil(8.0 * ratio * ratio);
    return uint32_t(std::clamp(phases, 8.0, 96.0));
}
struct JitterOffset { float x = 0.0f, y = 0.0f; };
// Each component is in (-0.5, 0.5): pixels of the render size, +X right, +Y down.
inline JitterOffset JitterAt(uint64_t frame, uint32_t phases) noexcept
{
    const uint32_t step = uint32_t(frame % (phases ? phases : 1)) + 1;
    return {Halton(step, 2) - 0.5f, Halton(step, 3) - 0.5f};
}

// Good frames in a row before the first evaluation, and how often a running DLSS may be stopped by a frame whose
// depth was drawn with two different offsets before jitter is given up for the chain (an engine that records the
// next frame while this one is presented can take a new offset in the middle of a frame).
inline constexpr uint32_t kDlssWarmFrames = 8;
inline constexpr uint32_t kDlssMixedStops = 4;
// globalfix.1: a running DLSS keeps its run through this many frames in a row without the scene's depth or proven
// vectors. Those frames are held (not evaluated) and its history is kept, so the run goes on without a reset when
// they come back. Before, one such frame stopped it, and the 8-frame warm-up and a reset followed. In State of Decay 2
// that was 96 stops in a session, which players saw as the upscaler switching off and on. Covers a missed frame, and
// a depth target the scene moved to (kDepthVanishFrames, then a frame or two for the vectors) at the same sizes.
inline constexpr uint32_t kDlssHoldFrames = 6;

// What DLSS's vectors are on a frame (gameinputs.6). The game's own, proven (eGame). Else, in a game that draws none
// DLSS could use (XCOM 2, 6 Dec: Unreal Engine 3 draws no velocity texture, so DLSS waited for proven vectors forever),
// the camera's motion the composer solved from how the picture moved, over the game's depth, once a fit of it has held
// lately (ePicture, [SceneFeed] DlssCameraMotion): right on everything that moves only with the camera, the camera's
// motion on whatever moves of itself, which may smear. Else zero vectors where DlssMotion=any allows them (eAny, for
// telling faults apart), or none: DLSS waits. Depth is DLSS's other need (DlssInputs::depth); the picture camera's
// vectors without the game's depth take everything as equally far, so DLSS waits for depth then as before.
enum class DlssMotion : uint32_t { eNone = 0, eGame = 1, ePicture = 2, eAny = 3 };
inline const char* DlssMotionName(DlssMotion motion) noexcept
{
    switch (motion) {
    case DlssMotion::eGame: return "game";
    case DlssMotion::ePicture: return "picture_camera";
    case DlssMotion::eAny: return "any";
    default: return "none";
    }
}
// `gameProven`: the composer wrote this frame's proven vectors of the game's; `pictureFit`: it ran the picture camera on
// this frame and a fit of it held within kCameraFitFrames.
inline DlssMotion DlssMotionFor(bool composed, bool gameProven, bool pictureFit, bool cameraSwitch, bool anyMotion) noexcept
{
    if (!composed) return DlssMotion::eNone;
    if (gameProven) return DlssMotion::eGame;
    if (pictureFit && cameraSwitch) return DlssMotion::ePicture;
    return anyMotion ? DlssMotion::eAny : DlssMotion::eNone;
}

// Provider bounds belong to a single output/mode pair. Absent bounds retain fixed-size warm-up.
struct RenderRange
{
    uint32_t minWidth = 0, minHeight = 0, maxWidth = 0, maxHeight = 0;
    bool Known() const noexcept { return minWidth && minHeight && minWidth <= maxWidth && minHeight <= maxHeight; }
    bool Contains(uint32_t w, uint32_t h) const noexcept
    {
        return Known() && w >= minWidth && w <= maxWidth && h >= minHeight && h <= maxHeight;
    }
};

inline bool ContainsRegion(uint64_t width, uint32_t height, uint32_t x, uint32_t y, uint32_t w, uint32_t h) noexcept
{
    return w && h && x < width && y < height && w <= width - x && h <= height - y;
}

struct DlssInputs
{
    bool asked = false;         // the switch is on and the chain's seat can carry DLSS
    bool ready = false;         // the seat's Streamline loaded the feature and reports it supported
    bool depth = false;         // the frame has the scene's own depth
    bool motion = false;        // the frame's vectors: DlssMotionFor said other than eNone
    bool mixedJitter = false;   // the frame's depth was drawn with more than one viewport offset
    // The game's own temporal anti-aliasing ran on this frame's picture (found, but not left out: its camera offset is
    // not known yet, or DLSS could not take its pass's place). DLSS replaces it or does not run: on top of it, it would
    // be one temporal filter over another (alpha.32).
    bool taaKept = false;
    bool formatOk = false;      // the output can be written: its format allows unordered access
    uint32_t feedWidth = 0, feedHeight = 0;        // depth and vectors
    uint32_t inputWidth = 0, inputHeight = 0;      // the image DLSS reads
    uint32_t outputWidth = 0, outputHeight = 0;    // the image it writes
    RenderRange range{};
    DlssQuality rangeQuality = DlssQuality::eNone;
};
enum class DlssState : uint32_t
{
    eOff = 0,            // switched off, or the seat is not one that carries it
    eUnavailable = 1,    // the files are missing, or the feature is not supported
    eWaitingDepth = 2,
    eWaitingMotion = 3,  // DLSS needs vectors that were proven: on wrong ones it smears
    eUnsupported = 4,    // these sizes or this format
    eWarming = 5,
    eRunning = 6,
};
inline const char* DlssStateName(DlssState state) noexcept
{
    switch (state) {
    case DlssState::eUnavailable: return "unavailable";
    case DlssState::eWaitingDepth: return "waiting_depth";
    case DlssState::eWaitingMotion: return "waiting_motion";
    case DlssState::eUnsupported: return "unsupported";
    case DlssState::eWarming: return "warming";
    case DlssState::eRunning: return "running";
    default: return "off";
    }
}
struct DlssStep
{
    DlssState state = DlssState::eOff;
    DlssQuality quality = DlssQuality::eNone;
    bool evaluate = false;      // run DLSS on this frame
    bool reset = false;         // and start its history again (the first frame of a run)
    const char* why = "";
};

// One per chain, asked once per frame. DLSS keeps history, so it runs only on an unbroken run of good frames: any
// frame it cannot use ends the run, and the next run starts with a reset.
class DlssGate
{
public:
    DlssStep Update(const DlssInputs& in) noexcept
    {
        waitsOnTaa_ = false;
        if (!in.asked) return Halt(DlssState::eOff, "switched_off");
        if (!in.ready) return Halt(DlssState::eUnavailable, "not_ready");
        if (!in.depth || !in.motion) {
            // globalfix.1 (kDlssHoldFrames): held, not stopped, while the run's sizes stay.
            if (running_ && held_ < kDlssHoldFrames && in.inputWidth == inputWidth_ && in.inputHeight == inputHeight_
                && in.outputWidth == outputWidth_ && in.outputHeight == outputHeight_) {
                ++held_;
                ++holds_;
                return {DlssState::eRunning, quality_, false, false, in.depth ? "held_no_proven_motion" : "held_no_depth"};
            }
            if (!in.depth) return Halt(DlssState::eWaitingDepth, "no_depth");
            return Halt(DlssState::eWaitingMotion, "no_proven_motion");
        }
        held_ = 0;
        DlssQuality quality = DlssQualityFor(in.inputWidth, in.inputHeight, in.outputWidth, in.outputHeight);
        const bool dynamic = in.range.Contains(in.inputWidth, in.inputHeight) && in.rangeQuality != DlssQuality::eNone;
        if (quality != DlssQuality::eNone && dynamic) quality = in.rangeQuality;
        if (in.range.Known() && !dynamic) return Halt(DlssState::eUnsupported, "provider_range", quality);
        if (quality == DlssQuality::eNone) return Halt(DlssState::eUnsupported, "scale");
        if (!in.formatOk) return Halt(DlssState::eUnsupported, "format", quality);
        // Depth, vectors and image are one picture at one size.
        if (in.feedWidth != in.inputWidth || in.feedHeight != in.inputHeight) return Halt(DlssState::eUnsupported, "depth_size", quality);
        if (in.mixedJitter) {
            if (running_ && mixedStops_ < kDlssMixedStops) ++mixedStops_;
            return Halt(DlssState::eWarming, "mixed_jitter", quality);
        }
        if (in.taaKept) {
            waitsOnTaa_ = true;
            return Halt(DlssState::eWarming, "game_taa_kept", quality);
        }
        const bool compatible = dynamic && in.range.Contains(inputWidth_, inputHeight_);
        if (quality_ != quality || in.outputWidth != outputWidth_ || in.outputHeight != outputHeight_
            || (!compatible && (in.inputWidth != inputWidth_ || in.inputHeight != inputHeight_))) {
            good_ = 0;
            running_ = false;
        }
        quality_ = quality;
        inputWidth_ = in.inputWidth;
        inputHeight_ = in.inputHeight;
        outputWidth_ = in.outputWidth;
        outputHeight_ = in.outputHeight;
        if (good_ < kDlssWarmFrames) ++good_;
        if (good_ < kDlssWarmFrames) {
            // The game's anti-aliasing stays left out through the warm-up too (taawarm.1). Asked for only while DLSS
            // ran or after a frame it held DLSS back, it came back on the first frame of the warm-up and held DLSS
            // back again there, every other frame (Subnautica, alpha.32 to slota.1: DLSS never ran).
            waitsOnTaa_ = true;
            return {DlssState::eWarming, quality, false, false, "warming"};
        }
        const bool reset = !running_;
        running_ = true;
        return {DlssState::eRunning, quality, true, reset, ""};
    }
    bool Running() const noexcept { return running_; }
    // The last frame had everything DLSS needs but the game's anti-aliasing left out (DlssInputs::taaKept), or was a
    // frame of the warm-up: the feed asks for it to be left out then, as it does while DLSS runs.
    bool WaitsOnGameTaa() const noexcept { return waitsOnTaa_; }
    // The evaluation failed or its image could not be shown: the frames that follow warm up again.
    void Stop() noexcept
    {
        good_ = held_ = 0;
        running_ = waitsOnTaa_ = false;
    }
    // Frames held by kDlssHoldFrames since the gate was made, and in the current streak.
    uint64_t Holds() const noexcept { return holds_; }
    uint32_t Held() const noexcept { return held_; }
    // The provider is changing modes. Keep the proven inputs and retry next frame, with history reset.
    // A full warm-up here can starve a provider that needs consecutive calls to finish switching.
    void Skipped() noexcept
    {
        waitsOnTaa_ = running_;
        running_ = false;
    }
    // False once a running DLSS was stopped kDlssMixedStops times by frames drawn with two offsets: it then runs on
    // frames that are not jittered, which costs sharpness and nothing else.
    bool JitterAllowed() const noexcept { return mixedStops_ < kDlssMixedStops; }
    uint32_t MixedStops() const noexcept { return mixedStops_; }

private:
    DlssStep Halt(DlssState state, const char* why, DlssQuality quality = DlssQuality::eNone) noexcept
    {
        good_ = held_ = 0;
        running_ = false;
        return {state, quality, false, false, why};
    }

    DlssQuality quality_ = DlssQuality::eNone;
    uint32_t good_ = 0, mixedStops_ = 0, held_ = 0;
    uint64_t holds_ = 0;
    uint32_t inputWidth_ = 0, inputHeight_ = 0, outputWidth_ = 0, outputHeight_ = 0;
    bool running_ = false, waitsOnTaa_ = false;
};

// ---- The game's own motion blur and temporal anti-aliasing ----
// Engines make both from the frame's motion vectors, the vectors SceneFeed takes, so they stay on in the game's
// settings (in many engines the vectors are drawn only while one of them is on). With SceneFeed on, the game's motion
// blur is left out of the picture, and its temporal anti-aliasing too while DLSS runs, which does that work. Both are
// found from how the frame's full-screen draws are wired, nothing an engine names:
//   - motion blur's last pass reads the vectors or an image made from them, a tile buffer made from them (an image no
//     more than a sixteenth of the scene's width and height), and one picture of the scene's size drawn this frame;
//     it reads nothing drawn by the previous frame, and writes one picture of that size;
//   - temporal anti-aliasing reads the vectors themselves, one picture of the scene's size drawn this frame, and at
//     least one drawn by the previous frame and not yet by this one (its history); it writes pictures of that size.
// A full-screen draw that reads the vectors, or an image made from them, and no picture of this frame makes its own
// images from them (the blur's tile buffers, and the like).
enum class GameEffect : uint32_t { eNone = 0, eMotionBlur = 1, eTemporalAa = 2 };

inline const char* GameEffectName(GameEffect effect) noexcept
{
    switch (effect) {
    case GameEffect::eMotionBlur: return "motion_blur";
    case GameEffect::eTemporalAa: return "temporal_aa";
    default: return "none";
    }
}

// A format a picture of the scene is drawn in: three colour channels or more.
inline bool PictureFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return true;
    default:
        return false;
    }
}

// One texture a full-screen draw reads (its pixel shader's), once however many slots hold it.
struct EffectRead
{
    uintptr_t id = 0;                            // which texture: compared, never used
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;    // the texture's
    bool vectors = false;                        // the scene's motion vectors
    bool made = false;                           // an image made from them this frame
    bool drawn = false;                          // drawn into this frame
    bool drawnBefore = false;                    // drawn into by the previous frame
    // 1 + its place among the textures drawn into this frame, the latest last (0: not drawn into this frame). Only
    // JudgeComputeEffect reads it.
    uint32_t order = 0;
};
// One texture it writes (a render target).
struct EffectWrite
{
    uintptr_t id = 0;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
struct EffectVerdict
{
    GameEffect effect = GameEffect::eNone;
    int picture = -1;            // the read whose picture the draw would have shown: this frame's
    bool makesFromVectors = false;
    uint32_t pictures = 0, histories = 0;
};

inline EffectVerdict JudgeEffect(const EffectRead* reads, uint32_t readCount, const EffectWrite* writes, uint32_t writeCount,
    uint32_t sceneWidth, uint32_t sceneHeight) noexcept
{
    EffectVerdict verdict;
    if (!sceneWidth || !sceneHeight) return verdict;
    const auto sceneSized = [&](uint32_t width, uint32_t height) { return width == sceneWidth && height == sceneHeight; };
    bool vectors = false, made = false, madeScene = false, tile = false;
    for (uint32_t index = 0; index < readCount; ++index)
    {
        const EffectRead& read = reads[index];
        if (read.vectors)
        {
            vectors = true;
            continue;
        }
        if (read.made)
        {
            made = true;
            madeScene = madeScene || sceneSized(read.width, read.height);
            tile = tile || (read.width && read.height && read.width * 16 <= sceneWidth && read.height * 16 <= sceneHeight);
            continue;
        }
        if (!sceneSized(read.width, read.height) || !PictureFormat(read.format)) continue;
        if (read.drawn)
        {
            ++verdict.pictures;
            verdict.picture = int(index);
        }
        else if (read.drawnBefore)
            ++verdict.histories;
    }
    if ((vectors || made) && !verdict.pictures) verdict.makesFromVectors = true;
    if (verdict.pictures != 1 || !writeCount) return verdict;
    const EffectRead& picture = reads[verdict.picture];
    for (uint32_t index = 0; index < writeCount; ++index)
    {
        const EffectWrite& write = writes[index];
        if (!sceneSized(write.width, write.height) || !PictureFormat(write.format) || write.id == picture.id) return verdict;
    }
    if (!verdict.histories && tile && (vectors || madeScene) && writeCount == 1) verdict.effect = GameEffect::eMotionBlur;
    else if (vectors && verdict.histories) verdict.effect = GameEffect::eTemporalAa;
    return verdict;
}

// A compute pass (alpha.25). Unreal Engine 4 runs its temporal anti-aliasing in compute (STAR WARS Jedi: Fallen Order)
// and binds every scene texture to every pass (depth, the G-buffers, the scene's colour, the vectors), so a pass
// reads several pictures drawn this frame and the full-screen rule above finds none. Here the pass is told by its
// history and its output: it reads the vectors, at least one picture of the scene's size drawn by the previous frame
// and not yet by this one, and pictures of this frame, of which the one drawn into last (EffectRead::order) is the
// one it shows; and it writes, through unordered-access views, at least one picture of the scene's size, none of them
// that picture, and besides them only images smaller than the scene both ways (Unreal's pass writes a half-size copy
// for its bloom when motion blur is off). Motion blur in compute is not looked for.
// An image of `baseWidth` x `baseHeight`'s shape (within two rows) at that size or larger, up to four times it each way:
// what Unreal's temporal upsampling writes, and keeps as its history, at the output's size (alpha.31). V1.8.1: the base
// may be the view's size rounded up to whole blocks (kTargetRounding), so any view that could have been rounded up to it
// counts: 2560x1440 is four rows off the shape of 1716x968, and is what a view of 1716x965 in it becomes.
inline bool ShapedLike(uint32_t width, uint32_t height, uint32_t baseWidth, uint32_t baseHeight) noexcept
{
    if (!baseWidth || !baseHeight || width < baseWidth || height < baseHeight || width > baseWidth * 4u || height > baseHeight * 4u)
        return false;
    const double slack = baseWidth >= 256 && baseHeight >= 128 ? double(kTargetRounding - 1) : 0.0;
    const double least = double(width) * (double(baseHeight) - slack) / double(baseWidth);
    const double most = double(width) * double(baseHeight) / (double(baseWidth) - slack);
    return double(height) >= least - 2.0 && double(height) <= most + 2.0;
}

inline EffectVerdict JudgeComputeEffect(const EffectRead* reads, uint32_t readCount, const EffectWrite* writes,
    uint32_t writeCount, uint32_t sceneWidth, uint32_t sceneHeight) noexcept
{
    EffectVerdict verdict;
    if (!sceneWidth || !sceneHeight) return verdict;
    const auto sceneSized = [&](uint32_t width, uint32_t height) { return width == sceneWidth && height == sceneHeight; };
    // The output and the history of a pass that upsamples are larger than the scene (alpha.31: Unreal below 100 %
    // screen percentage renders into targets of the scene's size, its pass reads them and writes the output's size).
    const auto sceneShaped = [&](uint32_t width, uint32_t height) { return ShapedLike(width, height, sceneWidth, sceneHeight); };
    bool vectors = false;
    uint32_t latest = 0;
    for (uint32_t index = 0; index < readCount; ++index)
    {
        const EffectRead& read = reads[index];
        if (read.vectors)
        {
            vectors = true;
            continue;
        }
        if (!PictureFormat(read.format)) continue;
        if (read.drawn)
        {
            if (!sceneSized(read.width, read.height)) continue;
            ++verdict.pictures;
            if (read.order > latest)
            {
                latest = read.order;
                verdict.picture = int(index);
            }
        }
        else if (read.drawnBefore && sceneShaped(read.width, read.height))
            ++verdict.histories;
    }
    if (!vectors || !verdict.histories || verdict.picture < 0 || !writeCount) return verdict;
    const EffectRead& picture = reads[verdict.picture];
    bool shows = false;
    for (uint32_t index = 0; index < writeCount; ++index)
    {
        const EffectWrite& write = writes[index];
        if (write.width < sceneWidth && write.height < sceneHeight) continue;   // a reduced copy
        if (!sceneShaped(write.width, write.height) || !PictureFormat(write.format) || write.id == picture.id) return verdict;
        shows = true;
    }
    if (shows) verdict.effect = GameEffect::eTemporalAa;
    return verdict;
}

// gameprofile.4: an anti-aliasing draw that writes the image the player sees itself, and its history beside it (Creation
// Engine: two targets, the second one the back buffer; the interface is drawn over it after). What it writes says that
// it is the last pass, so no path to the screen has to be traced; the rest is told as a compute pass is, by a history of
// the frame before, the vectors and the picture drawn last. `screen`: which of the two targets is the back buffer.
inline EffectVerdict JudgeDirectEffect(const EffectRead* reads, uint32_t readCount, const EffectWrite* writes,
    uint32_t writeCount, int screen, uint32_t sceneWidth, uint32_t sceneHeight) noexcept
{
    if (writeCount != 2 || screen < 0 || screen > 1 || writes[0].id == writes[1].id) return {};
    return JudgeComputeEffect(reads, readCount, writes, writeCount, sceneWidth, sceneHeight);
}

// gameprofile.4: whether an engine that leaves its smaller picture in a corner of the screen may render smaller. Only
// while the mod is seen to fill the screen at that engine's own pass, frame after frame, and not a frame longer: what is
// not filled shows as a corner picture. A few frames are let pass: a change of size can cost one or two.
// gameprofile.5: and only while DLSS does the filling. Where it refuses the smaller size for a second or two the player
// would be left with a stretched picture (Fallout 4, 22 Dec 2026: six seconds of 1279x719, one pixel short of what DLSS
// takes): back to the full size then, and tried again after a while.
// gameprofile.7: a pass lost again kShort times running, each within kBrief frames of the smaller size, is lost because of
// it: the picture would jump between two sizes for as long as that lasts. A pause of kPause frames each time then.
struct ScaleWhileTaken
{
    static constexpr uint32_t kTaken = 30, kMissed = 4, kIdle = 90, kRest = 900;
    static constexpr uint32_t kBrief = 120, kShort = 3, kPause = 600;
    uint32_t run = 0, missed = 0, idle = 0, rest = 0, held = 0, brief = 0;
    bool on = false;
    // `taken`: the pass was filled in this frame, by DLSS or stretched; `upscaled`: by DLSS.
    bool Update(bool asked, bool taken, bool upscaled) noexcept
    {
        if (!asked) {
            *this = {};
            return false;
        }
        run = taken && upscaled ? (std::min)(run + 1, kTaken) : 0;
        missed = taken ? 0 : missed + 1;
        idle = upscaled ? 0 : idle + 1;
        if (rest) --rest;
        if (on && idle > kIdle) rest = kRest;
        const bool was = on;
        on = on ? missed <= kMissed && idle <= kIdle : !rest && run >= kTaken;
        if (on) {
            if (++held >= kBrief) brief = 0;
        } else {
            if (was && held < kBrief && ++brief >= kShort) {
                rest = (std::max)(rest, kPause);
                brief = kShort - 1;
            }
            held = 0;
        }
        return on;
    }
};

// Only the traced path can replace a temporal pixel upscaler. The native
// bypass can only copy equal sizes. Look for a history at the output
// resolution and require a single current picture at the motion grid.
inline EffectVerdict JudgePixelEffect(const EffectRead* reads, uint32_t readCount, const EffectWrite* writes,
    uint32_t writeCount, uint32_t sceneWidth, uint32_t sceneHeight, bool traced) noexcept
{
    const auto plain = JudgeEffect(reads, readCount, writes, writeCount, sceneWidth, sceneHeight);
    if (!traced || writeCount != 1 || writes[0].width <= sceneWidth || writes[0].height <= sceneHeight
        || plain.effect != GameEffect::eNone) return plain;
    const auto scaled = JudgeComputeEffect(reads, readCount, writes, writeCount, sceneWidth, sceneHeight);
    if (scaled.effect != GameEffect::eTemporalAa || scaled.pictures != 1) return plain;
    for (uint32_t i = 0; i < readCount; ++i) {
        const auto& read = reads[i];
        if (read.drawnBefore && !read.drawn && !read.vectors && !read.made && read.id && read.id != writes[0].id
            && read.width == writes[0].width && read.height == writes[0].height && PictureFormat(read.format))
            return scaled;
    }
    return plain;
}

// ---- DirectX 12: where the anti-aliasing pass's place is taken (d3d12taa.1) ----
// The typeless family a copy stays inside (CopyTextureRegion, CopyResource): UNKNOWN for a format of no family, which
// copies only to itself.
inline DXGI_FORMAT CopyGroup(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}
inline bool CopiesTo(DXGI_FORMAT from, DXGI_FORMAT to) noexcept
{
    return from == to || (CopyGroup(from) != DXGI_FORMAT_UNKNOWN && CopyGroup(from) == CopyGroup(to));
}

// The formats DLSS writes as they are, so that a copy brings its image into an output of that format whatever format the
// picture it reads has (live.cpp's DlssOutputFormatLocked).
inline bool DlssWrites(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R11G11B10_FLOAT
        || format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM;
}

// ---- What an anti-aliasing pass makes of an 8-bit picture it writes as floats (taatone.1) ----
// The colour format a texture's values are shared and read as they are stored: a typeless texture's plain one.
inline DXGI_FORMAT TypedColour(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return format;
    }
}
// A finished 8-bit picture read and a float image written (Prey: R8G8B8A8 typeless into R16G16B16A16). No copy goes
// between the two, and the formats do not say what the floats are: the picture's values as stored (read through a plain
// view), or out of sRGB (read through an sRGB view, or decoded by the shader). An image of the other kind in the pass's
// place would leave the frame too bright or too dark, so what the game's own pass writes is measured first.
inline bool ToneOutput(DXGI_FORMAT picture, DXGI_FORMAT written) noexcept
{
    const DXGI_FORMAT group = CopyGroup(picture);
    return written == DXGI_FORMAT_R16G16B16A16_FLOAT
        && (group == DXGI_FORMAT_R8G8B8A8_TYPELESS || group == DXGI_FORMAT_B8G8R8A8_TYPELESS);
}
inline float SrgbDecode(float value) noexcept
{
    if (!(value > 0.0f)) return 0.0f;
    return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
}
enum class PassTone : uint32_t
{
    eUnknown = 0,
    ePlain = 1,      // the picture's values as stored
    eDecoded = 2,    // out of sRGB
    eOther = 3,      // neither: the game's pass keeps its place
};
inline const char* PassToneName(PassTone tone) noexcept
{
    switch (tone) {
    case PassTone::ePlain: return "as stored";
    case PassTone::eDecoded: return "out of sRGB";
    case PassTone::eOther: return "neither";
    default: return "unknown";
    }
}
// One small square of the frame, the mean of its pixels' three channels: of the picture as stored, of the picture out
// of sRGB (each value decoded, then the mean), and of what the pass wrote there.
struct ToneTile
{
    float plain = 0.0f, decoded = 0.0f, written = 0.0f;
};
constexpr uint32_t kToneTiles = 48, kToneTilesLeast = 8;
struct ToneRead
{
    PassTone tone = PassTone::eUnknown;
    uint32_t tiles = 0;                  // those that could tell
    float plain = 0.0f, decoded = 0.0f;  // the median distance to each, 1 being the distance between the two
};
// Anti-aliasing moves a square's mean little, so what was written lies near one of the two. Squares where the two are
// close (near black and white) tell nothing; the medians leave out squares that something moved through. Over one
// brightness alone a darkened picture looks like one out of sRGB, so the squares have to differ. Unknown: too few of
// them, or too alike (a fade, a loading screen).
inline ToneRead ReadPassTone(const ToneTile* tiles, uint32_t count) noexcept
{
    constexpr float kGapLeast = 0.06f, kNear = 0.15f, kSpreadLeast = 0.15f;
    ToneRead out;
    float plain[kToneTiles], decoded[kToneTiles], darkest = 1.0f, brightest = 0.0f;
    for (uint32_t index = 0; tiles && index < count && out.tiles < kToneTiles; ++index)
    {
        const ToneTile& tile = tiles[index];
        const float gap = tile.plain - tile.decoded;
        if (!(gap >= kGapLeast) || !std::isfinite(tile.written)) continue;
        plain[out.tiles] = std::fabs(tile.written - tile.plain) / gap;
        decoded[out.tiles] = std::fabs(tile.written - tile.decoded) / gap;
        darkest = (std::min)(darkest, tile.plain);
        brightest = (std::max)(brightest, tile.plain);
        ++out.tiles;
    }
    if (out.tiles < kToneTilesLeast || brightest - darkest < kSpreadLeast) return out;
    std::nth_element(plain, plain + out.tiles / 2, plain + out.tiles);
    std::nth_element(decoded, decoded + out.tiles / 2, decoded + out.tiles);
    out.plain = plain[out.tiles / 2];
    out.decoded = decoded[out.tiles / 2];
    out.tone = out.plain <= kNear ? PassTone::ePlain : out.decoded <= kNear ? PassTone::eDecoded : PassTone::eOther;
    return out;
}
// Settled once the reads that told anything agree kToneAgree times in a row. Every frame is measured at first, fewer
// later; a pass found to write neither is still looked at now and then: a menu or a film may be what was measured.
class PassToneProof
{
public:
    static constexpr uint32_t kToneAgree = 3, kToneQuick = 24, kToneLater = 8, kToneSlow = 60;
    void Add(const ToneRead& read) noexcept
    {
        if (reads_ < kToneQuick) ++reads_;
        if (read.tone == PassTone::eUnknown) return;
        last_ = read;
        if (read.tone != candidate_) {
            candidate_ = read.tone;
            agree_ = 0;
        }
        if (agree_ < kToneAgree) ++agree_;
    }
    PassTone Tone() const noexcept { return agree_ >= kToneAgree ? candidate_ : PassTone::eUnknown; }
    // DLSS's image can go where the pass writes, in the values the game expects there.
    bool Known() const noexcept { return Tone() == PassTone::ePlain || Tone() == PassTone::eDecoded; }
    const ToneRead& Last() const noexcept { return last_; }
    uint32_t FramesToNext() const noexcept
    {
        return reads_ < kToneQuick ? 1u : Tone() == PassTone::eOther ? kToneSlow : kToneLater;
    }

private:
    ToneRead last_;
    PassTone candidate_ = PassTone::eUnknown;
    uint32_t agree_ = 0, reads_ = 0;
};

// The outputs of a pass judged temporal anti-aliasing (JudgeComputeEffect, or JudgeEffect for a full-screen draw) and
// what each can take. `takes`: bit i set where output i is written whole at the picture's size in its copy family, so
// the picture can be copied over it (the pass left out) or DLSS's image at that size can. `dlss`: the output DLSS's
// image goes into when DLSS takes the pass's place: the first that takes the picture, else the first written whole, of
// the picture's shape at its size or larger (alpha.31: a pass that upsamples), in its family or (V1.8.1: Unreal Engine 5
// reads an R11G11B10 picture and writes R16G16B16A16) in a format DLSS writes, and covered by the pass's thread groups
// (0, 0: not known, a draw). `others`: outputs that take nothing (a reduced copy for the game's bloom): the pass has to
// run for them.
struct TaaOutputs
{
    uint32_t takes = 0;
    int dlss = -1;
    uint32_t others = 0;
};
inline TaaOutputs PlaceTaaOutputs(const EffectRead& picture, const EffectWrite* writes, const bool* whole, uint32_t count,
    uint32_t groupsX, uint32_t groupsY, shader_threads::Group threads = {}) noexcept
{
    TaaOutputs out;
    if (!writes || !whole) return out;
    const uint32_t limit = (std::min)(count, 32u);
    for (uint32_t index = 0; index < limit; ++index)
    {
        const EffectWrite& write = writes[index];
        const bool family = CopiesTo(picture.format, write.format);
        const bool takes = whole[index] && family && write.width == picture.width && write.height == picture.height;
        if (takes) {
            out.takes |= 1u << index;
            if (out.dlss < 0) out.dlss = int(index);
            continue;
        }
        ++out.others;
    }
    if (out.dlss >= 0) return out;
    for (uint32_t index = 0; index < limit; ++index)
    {
        const EffectWrite& write = writes[index];
        if (whole[index] && (CopiesTo(picture.format, write.format) || DlssWrites(write.format))
            && ShapedLike(write.width, write.height, picture.width, picture.height)
            && (CoversImage(groupsX, groupsY, write.width, write.height, threads) || (!groupsX && !groupsY))) {
            out.dlss = int(index);
            --out.others;   // DLSS's image covers it
            break;
        }
    }
    return out;
}

// How many bytes of a pass's constant buffer at `address` can be read: `declared` where a view says its size (a
// constant buffer view in a table), else up to the end of the 4 KB page it starts in. A root constant buffer has no
// size, and memory is mapped a page at a time, so the rest of a page the pass reads from is there; past it may not
// be. At most `most`, in whole 16-byte registers.
inline uint32_t ConstantWindow(uint64_t address, uint32_t declared, uint32_t most) noexcept
{
    if (!address) return 0;
    uint64_t window = declared ? declared : 4096u - (address & 4095u);
    window = (std::min)(window, uint64_t(most));
    return uint32_t(window & ~uint64_t(15));
}

// ---- The game's own camera offset (alpha.10; alpha.11: need not centre on zero) ----
// A game with temporal anti-aliasing moves its camera by a sub-pixel offset every frame and hands the offset to its
// anti-aliasing pass in that pass's constants. With the pass left out, DLSS takes its place and needs that offset.
// FindGameJitter looks for it in the pass's constants over consecutive frames, without knowing the engine: a pair of
// neighbouring floats (one constant buffer) that changes nearly every frame (each axis at least every fourth: some
// patterns move one axis at a time), repeats exactly after a period of 4 frames or more, up to half the frames searched
// (the sample sequences engines use: 8 or 16 mostly; Unreal's temporal upsampling lengthens its own to 8 / scale^2,
// 18 frames at 67 %, 23 at 58 %, 32 at 50 %, 72 at 33 %, alpha.31), and in one of three units (pixels; texture coordinates, times the scene's size; clip space, times half of it)
// stays within about half a pixel of zero while moving over a tenth of one or more. It need not centre on zero:
// Subnautica's moves between 0 and +0.225 pixel across and 0 and +0.4 down. Where one pair is another delayed by a
// frame (an engine keeping last frame's offset too), the leading one is this frame's. Where it is kept in pixels too,
// the pixels are taken (alpha.26): Unreal Engine 4 keeps it in its projection (clip space, y up where Unity's runs
// down, at the view's scale) and in pixels. Only pixels outrank the order: a pair of matrix entries the offset moves
// can pass for texture coordinates (Subnautica's at slot 2 floats 52-53), never for pixels. The period is what makes
// it usable: the constants are read back a few frames late, and the offset a frame is drawn with is the one a period
// earlier.
struct GameJitterFind
{
    bool found = false;
    uint32_t index = 0;            // the pair's first float in a frame's row
    uint32_t period = 0;           // frames after which it repeats
    float scaleX = 0.0f, scaleY = 0.0f;   // pixels of the scene per stored unit
    const char* unit = "none";     // "pixels", "uv", "clip"
    uint32_t candidates = 0;       // pairs that qualified, before a delayed copy was dropped
    // For the log when none is found: pairs passed over as not numbers below 1 in every frame, too steady, never
    // repeating, or outside a pixel in every unit; and the first that repeated but fit no unit (index -1: none), with
    // its largest values as stored.
    uint32_t notNumbers = 0, steady = 0, unrepeated = 0, outOfPixel = 0;
    int nearIndex = -1;
    uint32_t nearPeriod = 0;
    float nearX = 0.0f, nearY = 0.0f;
};

constexpr uint32_t kMinGameJitterPeriod = 4;

inline bool SameBits(float a, float b) noexcept
{
    uint32_t x = 0, y = 0;
    std::memcpy(&x, &a, sizeof(x));
    std::memcpy(&y, &b, sizeof(y));
    return x == y;
}

// ---- Unreal Engine's console variables (alpha.30, unreal_cvars.h) ----
// FConsoleManager keeps its console objects in a TMap<FString, IConsoleObject*>. One entry as it lies in memory: the
// name's buffer, its length with the terminating zero, the buffer's capacity, then the object.
struct ConsoleMapEntry
{
    uint64_t name = 0;
    int32_t length = 0, capacity = 0;
    uint64_t object = 0;
};
inline bool ConsoleEntryOf(const ConsoleMapEntry& entry, uint64_t name, int32_t length) noexcept
{
    return entry.name == name && entry.length == length && entry.capacity >= length && entry.capacity < 4096 && entry.object
        && (entry.object & 7) == 0;
}
// indiefix.2: the engine's own way to a variable's value. A TAutoConsoleVariable<T> is a static object of the game's: its
// vtable, the console object, and a pointer to the value pair inside that object, through which the engine reads it
// (`mov rax, [record + 16]; movss xmm, [rax]`: Fallen Order on Unreal Engine 4 and Subnautica 2 on 5). Where the pair lies
// in the object, from the two pointers side by side; -1: not such a record.
inline int ConsoleRecordOffset(uint64_t object, uint64_t value, size_t from, size_t size) noexcept
{
    if (!object || value <= object || (value & 3) || size < 8 || size > INT32_MAX) return -1;
    const uint64_t offset = value - object;
    return offset >= from && offset <= size - 8 ? int(offset) : -1;
}
// The pair there, the same twice (while nothing is changing it).
inline bool SamePairAt(const uint8_t* bytes, size_t size, size_t at, uint32_t& bits) noexcept
{
    if (!bytes || size < 8 || at > size - 8 || (at & 3)) return false;
    uint32_t second = 0;
    std::memcpy(&bits, bytes + at, sizeof(bits));
    std::memcpy(&second, bytes + at + 4, sizeof(second));
    return bits == second;
}
// r.ScreenPercentage: 0 or less is Unreal Engine 5's default, "determined by r.ScreenPercentage.Default".
inline bool PercentageValue(uint32_t bits, float& percent) noexcept
{
    std::memcpy(&percent, &bits, sizeof(percent));
    return percent >= -100.0f && percent <= 400.0f;   // false for a NaN
}
// In a copy of an FConsoleVariable<float>'s first bytes: where its value is kept, twice (TConsoleVariableData: the game
// thread's copy and the render thread's, the same while nothing is changing it). Refuse multiple plausible
// fields or an unaligned pair. Publication compares both halves of one aligned 64-bit word.
inline int ValuePairOffset(const uint8_t* bytes, size_t size, size_t from, float low, float high) noexcept
{
    if (!bytes || from > size || size < 8 || size > INT32_MAX) return -1;
    int found = -1;
    for (size_t at = (from + 3) & ~size_t(3); at <= size - 8; at += 4)
    {
        float first = 0.0f, second = 0.0f;
        std::memcpy(&first, bytes + at, sizeof(first));
        std::memcpy(&second, bytes + at + 4, sizeof(second));
        if (SameBits(first, second) && first >= low && first <= high) {
            if (found >= 0 || (at & 7)) return -1;
            found = int(at);
        }
    }
    return found;
}
// V1.8.1, for the log of what such an object holds: a float of up to three decimals or a third (67, 66.667, 1.5), as a
// setting has. Addresses, text and measured values are none, but for the odd one that happens to look like it.
inline bool SettingNumber(uint32_t bits, float& value) noexcept
{
    std::memcpy(&value, &bits, sizeof(value));
    if (!(value >= 0.01f && value <= 1000.0f)) return false;
    const double thirds = double(value) * 3000.0;
    return std::fabs(thirds - std::round(thirds)) <= 0.02 + thirds * 1.2e-7;
}
// The int variables are FConsoleVariable<int32>, of the same layout: their pair at the float one's place, equal and
// within [low, high].
inline bool IntPairAt(const uint8_t* bytes, size_t size, size_t at, int32_t low, int32_t high, int32_t& value) noexcept
{
    if (!bytes || size < 8 || at > size - 8 || (at & 7)) return false;
    int32_t first = 0, second = 0;
    std::memcpy(&first, bytes + at, sizeof(first));
    std::memcpy(&second, bytes + at + 4, sizeof(second));
    value = first;
    return first == second && first >= low && first <= high;
}

// V1.8.1: a depth that keeps going away for longer than a running DLSS rides through (kDlssHoldFrames) would switch DLSS
// off and on for as long as that lasts, and change the frame generator's inputs with it. After a few such gaps close
// together the depth is left out until it has been there without a break for a while. Shorter gaps are none of this.
struct DepthSteady
{
    static constexpr uint32_t kGaps = 4, kWindow = 600, kCalm = 180;
    std::array<uint64_t, kGaps> gaps{};
    uint64_t frame = 0;
    uint32_t next = 0, missing = 0, calm = 0;
    bool seen = false, held = false;
    // Once a frame: whether its depth is used.
    bool Update(bool fresh) noexcept
    {
        ++frame;
        if (!fresh) {
            calm = 0;
            if (seen && ++missing == kDlssHoldFrames + 1) {
                gaps[next++ % kGaps] = frame;
                if (next >= kGaps && frame - gaps[next % kGaps] < kWindow) held = true;
            }
            return false;
        }
        seen = true;
        missing = 0;
        if (held && ++calm >= kCalm) {
            held = false;
            next = 0;
        }
        return !held;
    }
};

// V1.8.1 (DirectX 12; indiefix.2: DirectX 11 too): a game whose anti-aliasing pass is found every frame and never taken (an output, a size or a camera
// offset the observer cannot follow) would hold DLSS back for good. After this many such frames in a row DLSS runs on the
// finished picture, as it does in a game with no such pass, until the pass is taken or the scene's size changes.
struct KeptTaa
{
    static constexpr uint32_t kFrames = 600;
    static constexpr uint32_t kGone = 120;
    uint32_t frames = 0, width = 0, height = 0;
    bool over = false;
    uint32_t unseen = 0;
    // indiefix.2, once a frame in which the pass was not found: the game switched it off, or it was switched off for it.
    void Unseen() noexcept
    {
        if (over && ++unseen >= kGone) Taken();
    }
    // Once a frame with the scene's depth size: `held`: DLSS had everything but that pass. True: `over` changed.
    bool Update(bool held, uint32_t w, uint32_t h) noexcept
    {
        const bool before = over;
        if (w && h && (w != width || h != height)) *this = {0, w, h, false};
        unseen = 0;
        if (held && !over && ++frames >= kFrames) over = true;
        return over != before;
    }
    void Taken() noexcept
    {
        frames = unseen = 0;
        over = false;
    }
};

// V1.8.1, a DirectX 12 Unreal game: the screen percentage is set only once the value found in the game's memory says
// what the scene is seen to render at. A value that does not is another field, or one the game does not follow.
inline bool ScreenPercentageFits(float percent, uint32_t scene, uint32_t window) noexcept
{
    return percent >= 10.0f && percent <= 400.0f && scene && window
        && std::fabs(100.0 * double(scene) / double(window) - double(percent)) <= 2.0;
}
// When it is set: after DLSS has taken the place of the game's anti-aliasing pass for a while at the game's own size, so
// that something is there to upscale. The smaller size makes the engine run another version of the pass, which has to
// be found again; when DLSS does not come back at it the game gets its own size again, and a few tries are all.
struct UnrealScale
{
    static constexpr uint32_t kTaken = 30, kHold = 240, kAttempts = 3;
    bool on = false;
    uint32_t attempts = 0;
    uint64_t since = 0;
    // `takenFrame`: the last frame DLSS took the pass in; `takenRun`: how many in a row.
    bool Update(bool asked, bool fits, uint64_t frame, uint64_t takenFrame, uint32_t takenRun) noexcept
    {
        if (!asked) {
            *this = {};
            return false;
        }
        if (on) {
            if (frame > (std::max)(since, takenFrame) + kHold) on = false;
        } else if (fits && takenFrame + 2 >= frame && takenRun >= kTaken && attempts < kAttempts) {
            on = true;
            since = frame;
            ++attempts;
        }
        return on;
    }
};

// unrealup.1: a DirectX 12 Unreal game below 100 % with r.TemporalAA.Upsampling at 0 (Grounded: 77 %, 1480x832 of
// 1920x1080). Its anti-aliasing pass works at the scene's size and a later pass stretches the picture, so there is no
// pass for DLSS to upscale in, and UnrealScale waits for DLSS to take one. True: a pass seen like that. Its output is as
// large as the part of the picture the scene fills, or that rounded up to whole blocks, and smaller than the window.
inline bool TaaAtSceneSize(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight, uint32_t windowWidth,
    uint32_t windowHeight) noexcept
{
    return width && height && outputWidth >= width && outputWidth - width < kTargetRounding && outputHeight >= height
        && outputHeight - height < kTargetRounding && outputWidth < windowWidth && outputHeight < windowHeight;
}
// When temporal upsampling is set for such a game, at the size it renders at already: the pass then writes the window's
// size, and DLSS can take its place. It is given back when DLSS does not take the pass for a while with a scene on the
// screen, and a few tries are all. Loading screens and menus count for nothing. UnrealScale's smaller size loses the pass
// for a while too: that one gives up first (kHold), and this one goes on at the game's size.
struct UnrealUpsample
{
    static constexpr uint32_t kSeen = 30, kMissed = 2 * UnrealScale::kHold, kAttempts = 3, kSteady = 600;
    bool on = false;
    uint32_t attempts = 0, seen = 0, missed = 0, taken = 0;
    // A frame DLSS did not take the pass in. `scene`: its depth was drawn. `atSceneSize`: TaaAtSceneSize.
    void Frame(bool scene, bool atSceneSize) noexcept
    {
        if (!scene) return;
        seen = atSceneSize ? (std::min)(seen + 1, kSeen) : 0;
        if (on && missed < kMissed) ++missed;
    }
    // One it took it in. Once that has lasted, the tries start over: a later scene is not judged by an earlier one.
    void Taken() noexcept
    {
        seen = missed = 0;
        if (taken < kSteady && ++taken == kSteady) attempts = 0;
    }
    // `asked`: DLSS wants the pass's place. `fits`: the screen percentage found says what the scene renders at, so the
    // variables found are the ones the game follows.
    bool Update(bool asked, bool fits) noexcept
    {
        if (!asked) {
            *this = {};
            return false;
        }
        if (on ? missed >= kMissed : fits && seen >= kSeen && attempts < kAttempts) {
            on = !on;
            if (on) ++attempts;
            seen = missed = taken = 0;
        }
        return on;
    }
};

// A CVar is ours only after a successful replacement. If the game changes it during an
// override, preserve that newer value on the next Off transition.
struct ConsoleOverride
{
    bool owned = false;
    uint32_t original = 0, applied = 0;

    template<class Exchange>
    bool Update(bool on, uint32_t current, uint32_t wanted, Exchange exchange) noexcept
    {
        if (owned && current != applied) owned = false;
        if (!on) {
            if (!owned) return true;
            if (!exchange(applied, original)) return false;
            owned = false;
            return true;
        }
        if (current == wanted) return true;
        if (!exchange(current, wanted)) return false;
        if (!owned) original = current;
        applied = wanted;
        owned = true;
        return true;
    }
};

// `rows`: `frames` consecutive frames, oldest first, `stride` floats each (a float that was not read is NaN);
// `block`: floats per constant buffer in a row (a pair never spans two).
inline GameJitterFind FindGameJitter(const float* rows, uint32_t frames, uint32_t stride, uint32_t block, uint32_t sceneWidth,
    uint32_t sceneHeight) noexcept
{
    GameJitterFind best, tally;
    if (!rows || frames < 16 || stride < 2 || !block || !sceneWidth || !sceneHeight) return best;
    const auto at = [&](uint32_t frame, uint32_t index) { return rows[size_t(frame) * stride + index]; };
    constexpr uint32_t kMaxCandidates = 32;
    GameJitterFind found[kMaxCandidates];
    uint32_t count = 0;
    for (uint32_t index = 0; index + 1 < stride; ++index)
    {
        // A float2 never crosses a 16-byte constant register, nor a constant buffer.
        if ((index + 1) % block == 0 || index % 4 == 3) continue;
        float lowX = 0.0f, highX = 0.0f, lowY = 0.0f, highY = 0.0f;
        uint32_t changesX = 0, changesY = 0, changes = 0;
        bool usable = true;
        for (uint32_t frame = 0; frame < frames; ++frame)
        {
            const float x = at(frame, index), y = at(frame, index + 1);
            if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) >= 1.0f || std::fabs(y) >= 1.0f) {
                usable = false;
                break;
            }
            lowX = frame ? (std::min)(lowX, x) : x;
            highX = frame ? (std::max)(highX, x) : x;
            lowY = frame ? (std::min)(lowY, y) : y;
            highY = frame ? (std::max)(highY, y) : y;
            if (!frame) continue;
            const bool movedX = !SameBits(x, at(frame - 1, index)), movedY = !SameBits(y, at(frame - 1, index + 1));
            changesX += movedX ? 1u : 0u;
            changesY += movedY ? 1u : 0u;
            changes += movedX || movedY ? 1u : 0u;
        }
        if (!usable) {
            ++tally.notNumbers;
            continue;
        }
        // Nearly every frame a new offset, each axis moving at least every fourth frame.
        if (changes * 4 < (frames - 1) * 3 || changesX * 4 < frames - 1 || changesY * 4 < frames - 1) {
            ++tally.steady;
            continue;
        }
        uint32_t period = 0;
        for (uint32_t candidate = kMinGameJitterPeriod; candidate * 2 <= frames; ++candidate)
        {
            bool repeats = true;
            for (uint32_t frame = candidate; frame < frames && repeats; ++frame)
                repeats = SameBits(at(frame, index), at(frame - candidate, index))
                    && SameBits(at(frame, index + 1), at(frame - candidate, index + 1));
            if (repeats) {
                period = candidate;
                break;
            }
        }
        if (!period) {
            ++tally.unrepeated;
            continue;
        }
        // The unit: the largest scale that keeps it within about half a pixel of zero and still moves it over a tenth
        // of one on each axis.
        const float reachX = (std::max)(std::fabs(lowX), std::fabs(highX)), reachY = (std::max)(std::fabs(lowY), std::fabs(highY));
        const float spreadX = highX - lowX, spreadY = highY - lowY;
        struct Unit { float x, y; const char* name; };
        const Unit units[] = {{float(sceneWidth), float(sceneHeight), "uv"}, {float(sceneWidth) * 0.5f, float(sceneHeight) * 0.5f, "clip"},
            {1.0f, 1.0f, "pixels"}};
        const Unit* chosen = nullptr;
        for (const Unit& unit : units)
        {
            if (reachX * unit.x <= 0.6f && reachY * unit.y <= 0.6f && spreadX * unit.x >= 0.1f && spreadY * unit.y >= 0.1f) {
                chosen = &unit;
                break;
            }
        }
        if (!chosen) {
            ++tally.outOfPixel;
            if (tally.nearIndex < 0) {
                tally.nearIndex = int(index);
                tally.nearPeriod = period;
                tally.nearX = reachX;
                tally.nearY = reachY;
            }
            continue;
        }
        if (count >= kMaxCandidates) continue;
        GameJitterFind& entry = found[count++];
        entry.found = true;
        entry.index = index;
        entry.period = period;
        entry.scaleX = chosen->x;
        entry.scaleY = chosen->y;
        entry.unit = chosen->name;
    }
    // A pair that is another one delayed by a frame is last frame's offset; a pair overlapping both of them (the
    // second float of one and the first of the other) is neither.
    bool follower[kMaxCandidates]{};
    int leaderOf[kMaxCandidates]{};
    for (uint32_t later = 0; later < count; ++later)
    {
        leaderOf[later] = -1;
        for (uint32_t earlier = 0; earlier < count && leaderOf[later] < 0; ++earlier)
        {
            if (earlier == later) continue;
            bool delayed = true;
            for (uint32_t frame = 1; frame < frames && delayed; ++frame)
                delayed = SameBits(at(frame, found[later].index), at(frame - 1, found[earlier].index))
                    && SameBits(at(frame, found[later].index + 1), at(frame - 1, found[earlier].index + 1));
            if (delayed) {
                follower[later] = true;
                leaderOf[later] = int(earlier);
            }
        }
    }
    for (uint32_t later = 0; later < count; ++later)
    {
        if (!follower[later]) continue;
        const uint32_t was = found[later].index, now = found[leaderOf[later]].index;
        for (uint32_t entry = 0; entry < count; ++entry)
        {
            const uint32_t index = found[entry].index;
            if ((index == was + 1 && index + 1 == now) || (index == now + 1 && index + 1 == was)) found[entry].found = false;
        }
        found[later].found = false;
    }
    // A pair in pixels first; without one, the first found.
    for (uint32_t pass = 0; pass < 2 && !best.found; ++pass)
        for (uint32_t entry = 0; entry < count; ++entry)
        {
            if (!found[entry].found || (pass == 0 && std::strcmp(found[entry].unit, "pixels") != 0)) continue;
            best = found[entry];
            break;
        }
    best.candidates = count;
    best.notNumbers = tally.notNumbers;
    best.steady = tally.steady;
    best.unrepeated = tally.unrepeated;
    best.outOfPixel = tally.outOfPixel;
    best.nearIndex = tally.nearIndex;
    best.nearPeriod = tally.nearPeriod;
    best.nearX = tally.nearX;
    best.nearY = tally.nearY;
    return best;
}

// floor.2: the camera offset found before, looked for again at the same place once it was lost. A change of the game's
// resolution loses it (an offset stored in uv or clip units takes other values at another size, and four frames in a
// row then fail to repeat), and a whole search wants kJitterFrames frames of constants in a row: Subnautica, 5 Dec 2026,
// took 2.6 to 4.2 s after each change to find it again at the very place it was (slot 0, floats 24-25, every 8 frames),
// and kept the game's anti-aliasing, and DLSS off, meanwhile. Here only the pair at `known.index` is checked, over
// `frames` frames (at least 16, and two of its periods): in range in every frame, a new value nearly every frame,
// repeating every `known.period` frames, and within half a pixel and over a tenth of one in `known.unit` at this size.
// Found: `known` with the scale for this size.
inline GameJitterFind RefindGameJitter(const float* rows, uint32_t frames, uint32_t stride, const GameJitterFind& known,
    uint32_t sceneWidth, uint32_t sceneHeight) noexcept
{
    GameJitterFind out;
    if (!rows || !known.found || known.period < kMinGameJitterPeriod || known.index + 1 >= stride || !sceneWidth || !sceneHeight
        || frames < 16 || frames < 2 * known.period)
        return out;
    const auto at = [&](uint32_t frame, uint32_t index) { return rows[size_t(frame) * stride + index]; };
    float lowX = 0.0f, highX = 0.0f, lowY = 0.0f, highY = 0.0f;
    uint32_t changesX = 0, changesY = 0, changes = 0;
    for (uint32_t frame = 0; frame < frames; ++frame) {
        const float x = at(frame, known.index), y = at(frame, known.index + 1);
        if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) >= 1.0f || std::fabs(y) >= 1.0f) return out;
        lowX = frame ? (std::min)(lowX, x) : x;
        highX = frame ? (std::max)(highX, x) : x;
        lowY = frame ? (std::min)(lowY, y) : y;
        highY = frame ? (std::max)(highY, y) : y;
        if (!frame) continue;
        const bool movedX = !SameBits(x, at(frame - 1, known.index)), movedY = !SameBits(y, at(frame - 1, known.index + 1));
        changesX += movedX ? 1u : 0u;
        changesY += movedY ? 1u : 0u;
        changes += movedX || movedY ? 1u : 0u;
        if (frame >= known.period && !(SameBits(x, at(frame - known.period, known.index))
                && SameBits(y, at(frame - known.period, known.index + 1))))
            return out;
    }
    if (changes * 4 < (frames - 1) * 3 || changesX * 4 < frames - 1 || changesY * 4 < frames - 1) return out;
    float unitX = 1.0f, unitY = 1.0f;
    if (!std::strcmp(known.unit, "uv")) {
        unitX = float(sceneWidth);
        unitY = float(sceneHeight);
    } else if (!std::strcmp(known.unit, "clip")) {
        unitX = float(sceneWidth) * 0.5f;
        unitY = float(sceneHeight) * 0.5f;
    } else if (std::strcmp(known.unit, "pixels") != 0) return out;
    const float reachX = (std::max)(std::fabs(lowX), std::fabs(highX)), reachY = (std::max)(std::fabs(lowY), std::fabs(highY));
    if (!(reachX * unitX <= 0.6f && reachY * unitY <= 0.6f && (highX - lowX) * unitX >= 0.1f && (highY - lowY) * unitY >= 0.1f))
        return out;
    out = known;
    out.found = true;
    out.scaleX = unitX;
    out.scaleY = unitY;
    out.candidates = 1;
    out.notNumbers = out.steady = out.unrepeated = out.outOfPixel = 0;
    out.nearIndex = -1;
    return out;
}

// ---- slowspells.1: what is copied out of the game's constant buffers, and what a frame costs ----
// What a game writes into a buffer it mapped is copied out of memory meant for writing only, which is slow to read. The
// scene's camera is in one buffer of its size; a game may keep every object's constants in buffers of that size too
// (Prey: 256 bytes, near a thousand writes a frame). The buffers the frame's camera is found in are learnt over
// kLearnFrames frames with a camera, and from then on they alone are copied, until a frame that drew the scene has no
// camera in them. A camera that is in more buffers than there is room for, or leaves them soon each time (kTries times
// in a row before kSteady frames), is looked for in every buffer of its size, as before.
class CameraOwners
{
public:
    static constexpr uint32_t kMost = 4, kLearnFrames = 30, kSteady = 240, kTries = 8;
    // A frame that drew the scene, and the buffer its camera was found in (0: none). True: Alone() changed.
    bool Frame(uintptr_t buffer) noexcept
    {
        if (alone_) {
            if (buffer) {
                if (++held_ == kSteady) tries_ = 0;
                return false;
            }
            if (held_ < kSteady) ++tries_;
            alone_ = false;
            count_ = learnt_ = 0;
            return true;
        }
        if (!buffer || tries_ >= kTries) return false;
        bool known = false;
        for (uint32_t index = 0; index < count_; ++index) known = known || owners_[index] == buffer;
        if (!known) {
            if (count_ == kMost) {
                ++tries_;
                count_ = learnt_ = 0;
                return false;
            }
            owners_[count_++] = buffer;
        }
        if (++learnt_ < kLearnFrames) return false;
        alone_ = true;
        held_ = 0;
        return true;
    }
    bool Alone() const noexcept { return alone_; }
    bool Has(uintptr_t buffer) const noexcept
    {
        for (uint32_t index = 0; index < count_; ++index)
            if (owners_[index] == buffer) return true;
        return false;
    }
    uint32_t Count() const noexcept { return count_; }
    uintptr_t Owner(uint32_t index) const noexcept { return index < count_ ? owners_[index] : 0; }
    uint32_t Held() const noexcept { return held_; }

private:
    uintptr_t owners_[kMost]{};
    uint32_t count_ = 0, learnt_ = 0, held_ = 0, tries_ = 0;
    bool alone_ = false;
};

// While no camera is found for long, every buffer is still looked at, an eighth of them a frame: which frames of eight
// are a buffer's.
inline constexpr uint32_t kCameraTurns = 8;
inline bool CameraTurn(uintptr_t buffer, uint64_t frame) noexcept
{
    return (uint64_t(buffer) * 0x9E3779B97F4A7C15ull) >> 61 == frame % kCameraTurns;
}

// The frames between two status lines: how long each took from one present to the next, and how much of the longest was
// the mod's own work (cost.h). A pause of seconds (loading, the game in the background) is not a frame.
struct FrameSpans
{
    static constexpr double kSlow = 50.0, kPause = 2000.0;
    uint32_t frames = 0, slow = 0;
    double total = 0.0, own = 0.0, slowest = 0.0, slowestOwn = 0.0;
    void Add(double milliseconds, double ownMilliseconds) noexcept
    {
        if (!(milliseconds >= 0.0) || milliseconds >= kPause) return;
        ++frames;
        total += milliseconds;
        own += ownMilliseconds;
        if (milliseconds >= kSlow) ++slow;
        if (milliseconds > slowest) {
            slowest = milliseconds;
            slowestOwn = ownMilliseconds;
        }
    }
};

// ---- Unreal Engine's view buffer, read as the game writes it (ue4view.1) ----
// Unreal Engine 4 hands the passes of a view one uniform buffer (FViewUniformShaderParameters) and writes it with
// Map(WRITE_DISCARD) just before they use it: the observer copies what the game wrote at its Unmap, and at the
// anti-aliasing pass reads the copy of the buffer the pass has bound (STAR WARS Jedi: Fallen Order, 4.21: its compute
// pass's slot 1, 4 KB, the translated world-to-clip matrix in its first rows). Among its rows (float4s), in the
// engine's order (4.19 to 4.27):
//   ViewToClip      the projection, with this frame's camera offset added to its third row's x and y (clip space);
//   ViewToClipNoAA  straight after it: the same without the offset;
//   ClipToPrevClip  further on: this frame's clip-space position to the frame before's, without the offset;
//   TemporalAAJitter straight after that: this frame's offset in clip space (x, y), then the frame before's.
// The engine stores a matrix's rows one after the other and multiplies a row vector by it (clip = v M). The four are
// found by what they hold, not by where one version puts them: the first projection followed by itself without an
// offset, whose offset lies inside half a pixel of the scene, and the first row after both whose x and y are that
// offset. The offset found this way is exact for this very frame (the finder's, FindGameJitter, is the one a period
// earlier, read back a few frames late), and ClipToPrevClip is the camera's own motion, which the fill otherwise fits
// to the game's vectors. Unreal writes vectors only for what moves of itself (the rest of its velocity texture is
// exactly zero), so a fit there follows whatever moves; the game's matrix does not. Without TemporalAAJitter, the
// offset alone is known; without ViewToClipNoAA (versions before it), nothing, and the finder's offset stands. Not
// tried on Unreal Engine 5, whose buffer has ClipToPrevClipWithAA between ClipToPrevClip and TemporalAAJitter.
struct UnrealView
{
    bool found = false;          // a projection with this frame's offset in it
    int projection = -1;         // ViewToClip's first row
    bool withoutOffset = false;  // ViewToClipNoAA follows it (always, when found): the offset is the difference of the two
    int jitterRow = -1;          // TemporalAAJitter's row; -1: none found, and so no camera
    int cameraRow = -1;          // ClipToPrevClip's first row (the four rows before TemporalAAJitter)
    float clipX = 0.0f, clipY = 0.0f;       // this frame's offset in clip space, +Y up
    float pixelsX = 0.0f, pixelsY = 0.0f;   // the same in pixels of the scene, +Y down: Unreal's TemporalJitterPixels
    bool cameraKnown = false;
    float camera[11]{};          // ClipToPrevClip in live::FeedFrame::camera's form (UnrealCamera)
};

// slowspells.1: the smallest constant buffer looked at for it. The engine's own is over 2 KB in every version; one as small
// as this cannot be, and a game that is not Unreal's may write hundreds of small ones a frame.
inline constexpr uint32_t kUnrealViewBytes = 1024;

// A 4x4 matrix (16 floats, row after row) shaped as a perspective projection: a scale on x and y, the depth's terms in
// the third and fourth rows' third column, w = view z (the third row's last entry 1), and nothing else but the
// camera offset (and an off-centre shift) in the third row's first two entries.
inline bool UnrealProjection(const float* m) noexcept
{
    for (int index = 0; index < 16; ++index)
        if (!std::isfinite(m[index])) return false;
    // The engine writes those entries as exact zeros: a window across two matrices of the buffer seldom has them all.
    constexpr float zero = 1e-6f;
    const auto none = [&](int index) { return std::fabs(m[index]) <= zero; };
    return m[0] > 1e-3f && m[5] > 1e-3f && none(1) && none(2) && none(3) && none(4) && none(6) && none(7)
        && std::fabs(std::fabs(m[11]) - 1.0f) <= 1e-4f && none(12) && none(13) && none(15) && (!none(10) || !none(14));
}

// ClipToPrevClip as Unreal stores it (row-major, row vector times it) in live::FeedFrame::camera's form: with x, y, d
// this frame's NDC (+Y up) and depth, x' = (c0 x + c1 y + c2 d + c3) / w and so on, w's own term 1. False: not
// numbers, a w that does not depend on the point the way a camera's does, or a matrix far from any camera's.
inline bool UnrealCamera(const float* m, float out[11]) noexcept
{
    for (int index = 0; index < 16; ++index)
        if (!std::isfinite(m[index])) return false;
    const float scale = m[15];
    if (!(std::fabs(scale) > 1e-6f)) return false;
    // prev.x = x m0 + y m4 + d m8 + m12; prev.y = x m1 + y m5 + d m9 + m13; prev.w = x m3 + y m7 + d m11 + m15.
    const int order[11] = {0, 4, 8, 12, 1, 5, 9, 13, 3, 7, 11};
    for (int k = 0; k < 11; ++k)
    {
        out[k] = m[order[k]] / scale;
        if (!(std::fabs(out[k]) < 1e4f)) return false;
    }
    return true;
}

// Rows `row` to `row` + 3 of `values` (a buffer of `floats`), as one matrix; null past the end.
inline const float* UnrealMatrix(const float* values, uint32_t floats, int row) noexcept
{
    return row >= 0 && uint32_t(row) * 4 + 16 <= floats ? values + size_t(row) * 4 : nullptr;
}

// V1.8.1: the part of targets of `width` x `height` the view is drawn in, from the view buffer's own rows: ViewSizeAndInvSize
// (w, h, 1/w, 1/h) with BufferSizeAndInvSize of the same form within three rows after it, and ViewRectMin (x, y) in the
// row before. False: this buffer does not hold them for targets of that size.
inline bool UnrealViewRegion(const float* values, uint32_t floats, uint32_t width, uint32_t height, SceneRegion& out) noexcept
{
    if (!values || width < 64 || height < 64) return false;
    const uint32_t rows = floats / 4;
    const auto sized = [](const float* row, double w, double h) {
        return double(row[0]) == w && double(row[1]) == h && std::fabs(double(row[2]) * w - 1.0) <= 1e-3
            && std::fabs(double(row[3]) * h - 1.0) <= 1e-3;
    };
    const auto whole = [](float value) { return std::isfinite(value) && value >= 0.0f && value <= 16384.0f && value == std::floor(value); };
    for (uint32_t r = 1; r < rows; ++r)
    {
        const float* const view = values + size_t(r) * 4;
        const float* const corner = view - 4;
        if (!whole(view[0]) || !whole(view[1]) || view[0] < 64.0f || view[1] < 64.0f || view[0] > float(width) || view[1] > float(height)
            || !sized(view, view[0], view[1])) continue;
        bool buffer = false;
        for (uint32_t next = r + 1; next <= r + 3 && next < rows && !buffer; ++next)
            buffer = sized(values + size_t(next) * 4, width, height);
        if (!buffer || !whole(corner[0]) || !whole(corner[1]) || corner[0] + view[0] > float(width) || corner[1] + view[1] > float(height))
            continue;
        out = SceneRegion{};
        out.width = uint32_t(view[0]);
        out.height = uint32_t(view[1]);
        out.x = uint32_t(corner[0]);
        out.y = uint32_t(corner[1]);
        out.part = out.width != width || out.height != height;
        return true;
    }
    return false;
}

// The view buffer at a layout found before (`known`), or searched afresh (`known` not found): `values` is what the
// game wrote into the buffer the pass has bound, `floats` of it; the scene is `width` x `height` pixels. Not found
// when this buffer holds no projection with an offset at that place (another view's, a frame without an offset).
inline UnrealView ReadUnrealView(const float* values, uint32_t floats, uint32_t width, uint32_t height,
    const UnrealView& known = UnrealView{}) noexcept
{
    UnrealView view;
    if (!values || floats < 16 || !width || !height) return view;
    // Inside half a pixel, with a little room: |offset| <= 1 / size in clip space.
    const float limitX = 1.01f / float(width), limitY = 1.01f / float(height);
    const int rows = int(floats / 4);
    const auto offsetAt = [&](int row, float& x, float& y, bool& withoutOffset) {
        const float* const projection = UnrealMatrix(values, floats, row);
        if (!projection || !UnrealProjection(projection)) return false;
        // The same projection without the offset straight after it (ViewToClipNoAA): the difference is the offset (an
        // off-centre projection carries a shift of its own in those two entries). Required: last frame's projection
        // further on (PrevViewToClip) has an offset too but no such copy, and on a frame whose own offset is zero it
        // would pass for this frame's.
        const float* const next = UnrealMatrix(values, floats, row + 4);
        if (!next || !UnrealProjection(next)) return false;
        for (int index = 0; index < 16; ++index)
            if (index != 8 && index != 9 && !SameBits(projection[index], next[index])) return false;
        x = projection[8] - next[8];
        y = projection[9] - next[9];
        withoutOffset = true;
        return (x != 0.0f || y != 0.0f) && std::fabs(x) <= limitX && std::fabs(y) <= limitY;
    };
    const auto matches = [](float stored, float wanted) {
        return std::fabs(stored - wanted) <= 1e-3f * std::fabs(wanted) + 1e-9f;
    };
    // TemporalAAJitter: the first row after the projection (and its copy without the offset) whose x and y are this
    // frame's offset.
    const auto jitterAfter = [&](int from, float x, float y) {
        for (int row = from; row < rows; ++row)
            if (matches(values[row * 4], x) && matches(values[row * 4 + 1], y)) return row;
        return -1;
    };
    float x = 0.0f, y = 0.0f;
    bool withoutOffset = false;
    if (known.found)
    {
        if (!offsetAt(known.projection, x, y, withoutOffset) || withoutOffset != known.withoutOffset) return view;
        view.projection = known.projection;
        if (known.jitterRow < 0)
            view.jitterRow = jitterAfter(view.projection + (withoutOffset ? 8 : 4), x, y);
        else if (known.jitterRow < rows && matches(values[known.jitterRow * 4], x) && matches(values[known.jitterRow * 4 + 1], y))
            view.jitterRow = known.jitterRow;
    }
    else
    {
        for (int row = 0; row + 4 <= rows && view.projection < 0; ++row)
            if (offsetAt(row, x, y, withoutOffset)) view.projection = row;
        if (view.projection < 0) return view;
        view.jitterRow = jitterAfter(view.projection + (withoutOffset ? 8 : 4), x, y);
    }
    view.found = true;
    view.withoutOffset = withoutOffset;
    view.clipX = x;
    view.clipY = y;
    view.pixelsX = x * float(width) * 0.5f;
    view.pixelsY = -y * float(height) * 0.5f;
    const int cameraRow = view.jitterRow - 4;
    if (view.jitterRow >= 0 && cameraRow >= view.projection + (withoutOffset ? 8 : 4))
    {
        view.cameraRow = cameraRow;
        view.cameraKnown = UnrealCamera(values + size_t(cameraRow) * 4, view.camera);
    }
    return view;
}
// ---------------------------------------------------------------- Unity's camera (unityview.1)
// Unity's built-in render pipeline keeps the camera of the draws in flight in unity_MatrixVP (its UnityPerFrame
// constant buffer, 5.4 on), the projection as the GPU runs it (Direct3D's depth range, reversed where Unity reverses
// depth, its rows turned over for a render texture, and the camera offset of the game's anti-aliasing where that
// jitters the camera) times the view. Every vertex shader of the scene binds it (UnityObjectToClipPos multiplies by
// it), so the observer reads the buffers the scene's depth draws have bound (live_d3d11 ReadSceneCamera). Only
// unity_MatrixVP itself can be trusted there: Unity writes into a constant buffer only what the bound shader uses, so
// the projection, view and inverse view beside it hold whatever the last shader that used them left (Subnautica,
// 6 Dec: no four of them ever agreed). The product alone is found by its shape (SceneCameraAt), and the camera and
// its jitter are read off it.
// This frame's camera and the frame before's make ClipToPrevClip, the camera's exact motion (CameraClipToPrevClip): the
// fill takes it in place of a fit, so there is no fit to lose (Subnautica, 6 Dec: 661 of 8,700 frames had none), no
// picture to veto it (589 more were vetoed), and no surface too near to fill; the generator is given it for this very
// frame.
struct SceneCamera
{
    bool found = false;
    uint32_t offset = 0;           // floats into the buffer the matrix starts at
    bool columns = false;          // stored a column after a column (HLSL's packing of a cbuffer matrix), not by rows
    // Row after row (m[r * 4 + c]), the camera offset taken out: Direct3D's clip space from the world, in double.
    double viewProjection[16]{};
    // The centre offset taken out (the jitter of the game's own anti-aliasing), in pixels of the scene: +X right, +Y
    // down the depth's stored rows. Zero where the projection had none.
    float jitterX = 0.0f, jitterY = 0.0f;
    double focalY = 0.0;           // the projection's vertical scale (1 / tan of half the vertical field of view)
    double pixelShape = 0.0;       // gamecam.2: its pixels' width over height for the scene's shape (1 square)
};

// A centre offset of the projection no larger than this many pixels is the camera's jitter, not an off-centre
// projection, and is taken out: the fill's vectors are those of a camera that is not jittered, as the game's own are.
inline constexpr double kCameraJitterPixels = 0.75;
// A lens a game draws its scene with (unityview.3): a vertical scale (1 / tan of half the vertical field of view)
// between kCameraLensMin and kCameraLensMax (fields of view of about 169 to 4 degrees), and pixels no more than
// kCameraLensAspect times wider than tall or taller than wide (the horizontal scale over the vertical one, against the
// scene's own shape). gamecam.2: 1.2, from 2. The camera a scene is drawn with has the scene's shape, its pixels square
// to a few percent; a square view on a wide scene is another view's (a light's, a cube face's, or a view's rows read
// with its forward after them). Elden Ring, 6 Dec: a square 90-degree matrix at its 16:9 scene's depth draws (1.78)
// was taken for the camera, and its motion threw patches of the picture about in the generated frames.
inline constexpr double kCameraLensMin = 0.09, kCameraLensMax = 30.0, kCameraLensAspect = 1.2;

// 4x4 matrices in double, row after row: `a` times `b`.
inline void Multiply4(const double* a, const double* b, double* out) noexcept
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += a[row * 4 + k] * b[k * 4 + column];
            out[row * 4 + column] = sum;
        }
}

// The inverse of `m` by Gauss-Jordan elimination on the largest pivot; false where it has none.
inline bool Invert4(const double* m, double* out) noexcept
{
    double a[4][8]{};
    double largest = 0.0;
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            a[row][column] = m[row * 4 + column];
            a[row][column + 4] = row == column ? 1.0 : 0.0;
            largest = (std::max)(largest, std::fabs(m[row * 4 + column]));
        }
    if (!(largest > 0.0) || !std::isfinite(largest)) return false;
    for (int column = 0; column < 4; ++column)
    {
        int pivot = column;
        for (int row = column + 1; row < 4; ++row)
            if (std::fabs(a[row][column]) > std::fabs(a[pivot][column])) pivot = row;
        if (!(std::fabs(a[pivot][column]) > 1e-12 * largest)) return false;
        if (pivot != column)
            for (int k = 0; k < 8; ++k) std::swap(a[pivot][k], a[column][k]);
        const double scale = 1.0 / a[column][column];
        for (int k = 0; k < 8; ++k) a[column][k] *= scale;
        for (int row = 0; row < 4; ++row)
        {
            const double factor = a[row][column];
            if (row == column || factor == 0.0) continue;
            for (int k = 0; k < 8; ++k) a[row][k] -= factor * a[column][k];
        }
    }
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column) out[row * 4 + column] = a[row][column + 4];
    return true;
}

// The matrix at `offset` of `values` (a buffer of `floats`), stored by columns or by rows, read as a perspective
// camera's projection times its view, for a scene of `width` x `height` pixels. Its rows are clip space's x, y, z and
// w: w is the view's forward row (+-1 times it: a unit row in x, y and z for a camera that is not scaled); z is that row
// scaled and moved along w alone (the depth's range), or a constant alone (gamecam.2: a depth reversed to a far plane at
// infinity, the near plane's distance over the point's); x and y lie across w and across each other (the view's right and
// up, scaled by the lens), but for the projection's centre offset, which leans them along w. That lean is read off as
// the offset in NDC; one no larger than kCameraJitterPixels is the camera's jitter and is taken out. Not found where the
// matrix is not shaped so (a view, an object's matrix, an orthographic camera), where nothing moves the world (a bare
// projection such as glstate_matrix_projection, shaped as the product with a view that does nothing), where its lens
// is none a game draws with (kCameraLens*: Subnautica's stale neighbours read as rows passed for a 179-degree camera;
// gamecam.2: Elden Ring's square view on its wide scene), or where it has no inverse (a depth that is a constant).
inline SceneCamera SceneCameraAt(const float* values, uint32_t floats, uint32_t offset, bool columns, uint32_t width,
    uint32_t height) noexcept
{
    SceneCamera camera;
    if (!values || !width || !height || floats < 16 || offset > floats - 16) return camera;
    const float* const at = values + offset;
    const auto stored = [&](int row, int column) {
        return double(at[columns ? column * 4 + row : row * 4 + column]);
    };
    // Cheap first, as most places of a buffer are no camera: w's row is a unit row in x, y and z.
    const double wx = stored(3, 0), wy = stored(3, 1), wz = stored(3, 2);
    const double w2 = wx * wx + wy * wy + wz * wz;
    if (!(w2 >= 0.25 && w2 <= 4.0)) return camera;
    double m[16]{};
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            const double value = stored(row, column);
            if (!std::isfinite(value) || !(std::fabs(value) < 1e7)) return camera;
            m[row * 4 + column] = value;
        }
    const double* const r0 = m;
    const double* const r1 = m + 4;
    const double* const r2 = m + 8;
    const double* const r3 = m + 12;
    const auto dot3 = [](const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    // z: along w alone, and along it; or (gamecam.2) nothing but a constant, a depth reversed to a far plane at infinity
    // (near / distance). Rows read across two matrices make such a row of an affine matrix's last one too: the lens's
    // square pixels turn those away below.
    const double zAlong = dot3(r2, r3) / w2;
    double zAcross = 0.0;
    for (int k = 0; k < 3; ++k)
    {
        const double off = r2[k] - zAlong * r3[k];
        zAcross += off * off;
    }
    if (!(zAcross <= 1e-6 * dot3(r2, r2) + 1e-18)) return camera;
    if (!(std::fabs(zAlong) > 1e-9) && !(std::fabs(r2[3]) > 1e-9)) return camera;
    // x and y: what lies along w is the centre offset; the rest lies across w and across each other.
    const double shiftX = dot3(r0, r3) / w2, shiftY = dot3(r1, r3) / w2;
    double x[3]{}, y[3]{};
    for (int k = 0; k < 3; ++k)
    {
        x[k] = r0[k] - shiftX * r3[k];
        y[k] = r1[k] - shiftY * r3[k];
    }
    const double xLength = std::sqrt(dot3(x, x)), yLength = std::sqrt(dot3(y, y)), wLength = std::sqrt(w2);
    if (!(xLength > 1e-3 * wLength) || !(yLength > 1e-3 * wLength) || !(std::fabs(dot3(x, y)) <= 1e-3 * xLength * yLength))
        return camera;
    // The centre within a quarter of the picture of the middle; and a view that moves the world.
    if (!(std::fabs(shiftX) < 0.5) || !(std::fabs(shiftY) < 0.5)) return camera;
    if (!(std::fabs(r0[3]) + std::fabs(r1[3]) + std::fabs(r3[3]) > 1e-5)) return camera;
    // A lens a game draws with, its pixels about square for the scene's shape.
    const double focalX = xLength / wLength, focalY = yLength / wLength;
    const double pixelShape = focalX / focalY * double(width) / double(height);
    if (!(focalY >= kCameraLensMin && focalY <= kCameraLensMax) || !(pixelShape >= 1.0 / kCameraLensAspect && pixelShape <= kCameraLensAspect))
        return camera;
    // gamecam.2: z and w apart (a depth that is no constant): an inverse, as ClipToPrevClip takes.
    double inverse[16];
    if (!Invert4(m, inverse)) return camera;
    std::memcpy(camera.viewProjection, m, sizeof(camera.viewProjection));
    // The jitter: NDC x gains shiftX, NDC y shiftY (+Y up the rows' other way).
    const double pixelsX = shiftX * double(width) * 0.5, pixelsY = -shiftY * double(height) * 0.5;
    if (std::fabs(pixelsX) <= kCameraJitterPixels)
    {
        for (int k = 0; k < 4; ++k) camera.viewProjection[k] -= shiftX * r3[k];
        camera.jitterX = static_cast<float>(pixelsX);
    }
    if (std::fabs(pixelsY) <= kCameraJitterPixels)
    {
        for (int k = 0; k < 4; ++k) camera.viewProjection[4 + k] -= shiftY * r3[k];
        camera.jitterY = static_cast<float>(pixelsY);
    }
    camera.found = true;
    camera.offset = offset;
    camera.columns = columns;
    camera.focalY = focalY;
    camera.pixelShape = pixelShape;
    return camera;
}

// Every camera in what the game wrote into a constant buffer (`values`, `floats` of it), on every 16-byte boundary,
// by columns first, into `out` (`room` of them); how many. A buffer may hold more than one (a motion-vector pass's
// $Globals holds the camera of the frame before too); the observer counts each with the draws that bound it.
inline uint32_t FindSceneCameras(const float* values, uint32_t floats, uint32_t width, uint32_t height, SceneCamera* out,
    uint32_t room) noexcept
{
    uint32_t count = 0;
    for (uint32_t offset = 0; offset + 16 <= floats && count < room; offset += 4)
        for (int order = 0; order < 2 && count < room; ++order)
        {
            const SceneCamera camera = SceneCameraAt(values, floats, offset, order == 0, width, height);
            if (camera.found) out[count++] = camera;
        }
    return count;
}

// The first camera in the buffer (FindSceneCameras); not found where it holds none.
inline SceneCamera FindSceneCamera(const float* values, uint32_t floats, uint32_t width, uint32_t height) noexcept
{
    SceneCamera camera;
    FindSceneCameras(values, floats, width, height, &camera, 1);
    return camera;
}

// Two readings of one camera (the buffer seen at two batches of the same pass, or the same camera in two buffers).
inline bool SameSceneCamera(const SceneCamera& a, const SceneCamera& b) noexcept
{
    if (!a.found || !b.found) return false;
    for (int index = 0; index < 16; ++index)
        if (std::fabs(a.viewProjection[index] - b.viewProjection[index]) > 1e-6 * (1.0 + std::fabs(a.viewProjection[index])))
            return false;
    return true;
}

// ClipToPrevClip from this frame's camera (`current`) to the frame before's (`previous`), in live::FeedFrame::camera's
// form, with x and y Direct3D's NDC of the depth as it is stored (+Y up towards its first row) and d the depth as
// stored. False: no inverse, not numbers, or a w without a term of its own.
inline bool CameraClipToPrevClip(const SceneCamera& previous, const SceneCamera& current, float out[11]) noexcept
{
    if (!previous.found || !current.found || !out) return false;
    double inverse[16]{}, m[16]{};
    if (!Invert4(current.viewProjection, inverse)) return false;
    Multiply4(previous.viewProjection, inverse, m);
    const double scale = m[15];
    if (!(std::fabs(scale) > 1e-9)) return false;
    // Rows x, y and w of the matrix (row after row), each over w's own term.
    constexpr int order[11] = {0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14};
    float result[11]{};
    for (int k = 0; k < 11; ++k)
    {
        const double value = m[order[k]] / scale;
        if (!(std::fabs(value) < 1e4)) return false;
        result[k] = static_cast<float>(value);
    }
    std::memcpy(out, result, sizeof(result));
    return true;
}

// FeedFrame::camera with y and y' both turned over: for rows counted the other way, as the composer counts them where
// the scene's depth is read with its rows mirrored against the image it composes with (Unity's render texture against
// the presented frame).
inline void TurnCameraRows(float c[11]) noexcept
{
    c[1] = -c[1];
    c[4] = -c[4];
    c[6] = -c[6];
    c[7] = -c[7];
    c[9] = -c[9];
}

// The vertical field of view of the camera's projection, in degrees.
inline double CameraFovDegrees(const SceneCamera& camera) noexcept
{
    if (!camera.found || !(camera.focalY > 0.0)) return 0.0;
    return 2.0 * std::atan(1.0 / camera.focalY) * 180.0 / 3.14159265358979323846;
}

// gamecam.1: how far a ClipToPrevClip in FeedFrame::camera's form moves the picture where the camera's turn alone moves
// it, in pixels of a `width` x `height` output: at the centre and four points near the corners, on the depth's plane at
// infinity (whichever end of the depth that is: the smaller of the two ends' moves). 0 where it says nothing.
inline double CameraTurnPixels(const float c[11], uint32_t width, uint32_t height) noexcept
{
    if (!c || !width || !height) return 0.0;
    constexpr double points[5][2] = {{0.0, 0.0}, {-0.8, -0.8}, {0.8, -0.8}, {-0.8, 0.8}, {0.8, 0.8}};
    double ends[2] = {0.0, 0.0};
    for (int end = 0; end < 2; ++end)
    {
        const double d = double(end);
        for (const auto& point : points)
        {
            const double x = point[0], y = point[1];
            const double w = double(c[8]) * x + double(c[9]) * y + double(c[10]) * d + 1.0;
            if (!(w > 1e-6)) return 0.0;
            const double dx = (double(c[0]) * x + double(c[1]) * y + double(c[2]) * d + double(c[3])) / w - x;
            const double dy = (double(c[4]) * x + double(c[5]) * y + double(c[6]) * d + double(c[7])) / w - y;
            const double pixels = std::sqrt(dx * dx * double(width) * double(width) + dy * dy * double(height) * double(height)) * 0.5;
            if (!std::isfinite(pixels)) return 0.0;
            ends[end] = (std::max)(ends[end], pixels);
        }
    }
    return (std::min)(ends[0], ends[1]);
}

// gamecam.1: the game's camera (an observer's read, or the one handed to the game's frame generator) checked against
// the game's own vectors. On a frame composed with it, the composer counts the output texels whose own vector disagrees
// with the camera's motion ("off"), and of them those where the picture of the frame before matches the camera's motion
// clearly better ("backed", judged frames), whatever CameraMotion does with them (gamecam.2: Elden Ring, 6 Dec, ran
// CameraMotion=game, and a camera that was none went unchecked: only judged frames had told before). The game's main
// camera disagrees only where something moves of itself, or where the game's vectors leave the camera's motion out (as
// Subnautica's plants and the player's hands do), and there the picture may back it, too faintly to tell in murky
// water (camtrust.1, below: the world's picture). A camera that is not the one the frame was drawn
// with (another view's, a shadow map's, a frame late) disagrees nearly everywhere the picture moves, and the picture
// does not back it. A frame tells when at least kTellShare of its output has vectors of the game's:
//   against: judged, at least kAgainstShare of those off the camera, and the picture backing it on under kBackedShare
//            of them;
//   for: at most kForShare off while the camera turned lately (`turning`), or, judged, the picture backing it on at
//        least kForBackedShare of the texels off it.
// Each kVotes votes: kAgainstVotes of them against puts the camera out of use for kRestFrames frames (twice as long
// each time again, up to 2^kMaxRestShift times), the fill fitting the camera meanwhile, and then it is checked again.
// camtrust.1: the vectors alone cannot tell a wrong camera from vectors that leave the camera's motion out. Subnautica
// (6 Dec, fgoff.2) writes vectors on little but the player's hands and the plants, and neither follows the camera: in
// quick back-and-forth movement 77-94% of them were off the camera, the picture backed it on none of those, and the
// camera was put out three times in a minute, while the picture of the world showed it right (JudgeCS's moved/still
// 0.20-0.44 in those windows; the fit that took over 0.5-1.7, the shimmer back). So the world has its say first
// (CameraPicture): where the game wrote no vector, JudgeCS compares the picture with the one before where nothing
// moved ("still") and where the camera's motion says each place was ("moved").
//   the world speaks: judged, at least kPictureMinPoints places a frame;
//   it backs the camera: the picture moved (still at least kPictureMinSteps luma steps a place) and the camera's motion
//            explains it, moved at most kPictureBackShare of still: a vote for;
//   it refutes the camera: moved at least kPictureRefuteShare of still and kPictureMinSteps a place (a camera that does
//            not move while the picture does, Elden Ring's misread on gamecam.2; one that moves it the wrong way).
// A vote against needs the world to refute the camera, or not to speak (vectors nearly everywhere, as in Elden Ring):
// a still world under a still camera, with the hands moving, does not put it out either.
// picturetrust.1: in a game that writes no vectors at all, the world is the only witness (Shift At Midnight, 22 Dec: a
// camera whose motion fitted the picture up to eight times worse than none, used on every frame because nothing could
// vote). There it backs the camera as above, and refutes it only where the camera's motion is clearly worse than
// none, moved at least kPictureAloneShare of still: grain, a flickering lamp and fog bring the two level for a camera
// that is right. JudgeCS leaves out the places that stay put on the screen (staymask.1), so an interface or a weapon
// over a moving world says nothing against it.
struct CameraPicture
{
    uint64_t points = 0, still = 0, moved = 0;
};
struct CameraTrust
{
    static constexpr double kTellShare = 0.05;
    static constexpr double kAgainstShare = 0.6, kBackedShare = 0.1;
    static constexpr double kForShare = 0.2, kForBackedShare = 0.25;
    static constexpr uint32_t kVotes = 60, kAgainstVotes = 45;
    static constexpr uint64_t kRestFrames = 600;
    static constexpr uint32_t kMaxRestShift = 4;
    static constexpr double kTurningPixels = 2.0;      // CameraTurnPixels for a camera that turns
    static constexpr uint64_t kTurningFrames = 8;      // frames a turn counts for (the counts come back a few late)
    static constexpr uint64_t kPictureMinPoints = 64;  // places of the world a frame (JUDGE_MIN_POINTS)
    static constexpr double kPictureMinSteps = 1.0;    // luma steps a place, on average
    static constexpr double kPictureBackShare = 0.75, kPictureRefuteShare = 0.95, kPictureAloneShare = 1.25;

    // This round's votes; the frame the camera rests until; rounds decided, of them against; votes in all; the last
    // telling frame's share off the camera and, of that, backed by the picture; its world's moved/still (below 0 when
    // the world did not speak).
    uint32_t votesFor = 0, votesAgainst = 0;
    uint64_t restUntil = 0;
    uint32_t rounds = 0, distrusts = 0;
    uint64_t allFor = 0, allAgainst = 0;
    double lastOff = 0.0, lastBacked = 0.0, lastWorld = -1.0;
    bool lastAlone = false;                            // the last telling frame had no vectors: the world told alone

    bool Trusted(uint64_t frame) const noexcept { return frame >= restUntil; }

    // `frames` frames composed with the game's camera came back at frame `frame` (`judged`: all of them judged against
    // the picture): `texels` output texels, `vectored` of them with a vector of the game's, `off` of those off the
    // camera's motion, `backed` of those backed by the picture; `world`, JudgeCS's sums over them. True when this put
    // the camera out of use.
    bool Add(uint64_t frame, uint32_t frames, bool judged, uint64_t texels, uint64_t vectored, uint64_t off, uint64_t backed,
        bool turning, const CameraPicture& world = {}) noexcept
    {
        if (!frames || !texels || !Trusted(frame)) return false;
        const bool alone = !vectored;
        if (!alone && double(vectored) < kTellShare * double(texels)) return false;
        off = (std::min)(off, vectored);
        backed = (std::min)(backed, off);
        const double offShare = alone ? 0.0 : double(off) / double(vectored);
        const double backedShare = off ? double(backed) / double(off) : 0.0;
        const bool speaks = judged && world.points >= kPictureMinPoints * frames;
        const double still = double(world.still), moved = double(world.moved), places = double(world.points);
        const bool backs = speaks && still >= kPictureMinSteps * places && moved <= kPictureBackShare * still;
        const bool refutes = speaks && moved >= (alone ? kPictureAloneShare : kPictureRefuteShare) * still
            && moved >= kPictureMinSteps * places;
        if (alone && !backs && !refutes) return false;
        lastAlone = alone;
        lastOff = offShare;
        lastBacked = backedShare;
        lastWorld = speaks && world.still ? moved / still : -1.0;
        if (alone ? refutes : judged && offShare >= kAgainstShare && backedShare < kBackedShare && (!speaks || refutes))
        {
            votesAgainst += frames;
            allAgainst += frames;
        }
        else if ((!alone && offShare <= kForShare && turning) || (judged && off && backedShare >= kForBackedShare) || backs)
        {
            votesFor += frames;
            allFor += frames;
        }
        else
            return false;
        const uint32_t votes = votesFor + votesAgainst;
        if (votes < kVotes) return false;
        ++rounds;
        const bool against = uint64_t(votesAgainst) * kVotes >= uint64_t(kAgainstVotes) * votes;
        votesFor = votesAgainst = 0;
        if (!against) return false;
        restUntil = frame + (kRestFrames << (std::min)(distrusts, kMaxRestShift));
        ++distrusts;
        return true;
    }
};
// ---------------------------------------------------------------- the generator's camera (camfov.1)
// The fill's fit (live::FeedFrame::camera) maps this frame's clip space onto the frame before's:
//   x' = (c0 x + c1 y + c2 d + c3) / w,  y' = (c4 x + c5 y + c6 d + c7) / w,  w = c8 x + c9 y + c10 d + 1,
// with x, y in NDC (+Y up) and d the depth as captured. For a pinhole camera with K = diag(fx, fy, 1) that turns by
// R and moves by t (X_before = R X_now + t, view space +X right, +Y up, +Z forward), the depth's plane at infinity
// (d = 0 for reversed depth, 1 for standard) sees the turn alone: H = K R K^-1 / mu over (x, y, 1). For a turn of a
// few degrees R02 = -R20 and R12 = -R21, so fx^2 = -H02 / H20 (a turn about the vertical) and fy^2 = -H12 / H21 (about
// the horizontal), and fx = fy / aspect for square pixels. Every frame the camera turns gives the field of view; the
// generator gets the median of the last kLensSamples (GeneratorFov=auto) instead of a stand-in of 60 degrees.
inline constexpr uint32_t kLensSamples = 64;          // turns kept
inline constexpr uint32_t kLensMinSamples = 12;       // turns before an estimate is used
inline constexpr double kLensMinTurn = 0.006;         // tan of the smallest turn sampled (0.34 degrees)
inline constexpr double kLensMinFov = 20.0 * 3.14159265358979323846 / 180.0;    // vertical, radians
inline constexpr double kLensMaxFov = 120.0 * 3.14159265358979323846 / 180.0;

// [SceneFeed] GeneratorFov: "auto" (the estimate once it is known, else the stand-in), "standin" (60 degrees, as
// before camfov.1), or a vertical field of view in degrees (20 to 120). As FeedFrame::generatorFov: below 0 auto, 0
// the stand-in, above 0 that many radians.
inline float ParseGeneratorFov(const wchar_t* text) noexcept
{
    if (!text || !*text || !_wcsicmp(text, L"auto")) return -1.0f;
    if (!_wcsicmp(text, L"standin") || !_wcsicmp(text, L"stand-in") || !_wcsicmp(text, L"off")) return 0.0f;
    wchar_t* end = nullptr;
    const double degrees = std::wcstod(text, &end);
    if (end == text || (end && *end) || !(degrees * 3.14159265358979323846 / 180.0 >= kLensMinFov)
        || !(degrees * 3.14159265358979323846 / 180.0 <= kLensMaxFov))
        return -1.0f;
    return float(degrees * 3.14159265358979323846 / 180.0);
}

struct LensSample
{
    bool valid = false;
    double fovY = 0.0;      // vertical, radians
};

// The field of view one fit tells, when the camera turned enough to tell it.
inline LensSample SampleLens(const float c[11], bool reversed, double aspect) noexcept
{
    LensSample sample;
    if (!c || !(aspect > 0.0)) return sample;
    const double infinity = reversed ? 0.0 : 1.0;
    const double h22 = 1.0 + double(c[10]) * infinity;
    if (!(std::fabs(h22) > 1e-6)) return sample;
    const double h02 = (double(c[3]) + double(c[2]) * infinity) / h22, h12 = (double(c[7]) + double(c[6]) * infinity) / h22;
    const double h20 = double(c[8]) / h22, h21 = double(c[9]) / h22;
    double sum = 0.0, weights = 0.0;
    const double yaw = std::sqrt(std::fabs(h02 * h20)), pitch = std::sqrt(std::fabs(h12 * h21));
    if (yaw >= kLensMinTurn && h20 != 0.0 && -h02 / h20 > 0.0) {
        sum += yaw * yaw * aspect * aspect * (-h02 / h20);
        weights += yaw * yaw;
    }
    if (pitch >= kLensMinTurn && h21 != 0.0 && -h12 / h21 > 0.0) {
        sum += pitch * pitch * (-h12 / h21);
        weights += pitch * pitch;
    }
    if (!(weights > 0.0)) return sample;
    const double fy = std::sqrt(sum / weights);
    const double fov = 2.0 * std::atan(1.0 / fy);
    if (!(fov >= kLensMinFov && fov <= kLensMaxFov)) return sample;
    sample.valid = true;
    sample.fovY = fov;
    return sample;
}

// The median of the last kLensSamples turns' fields of view.
class LensEstimate
{
public:
    void Add(const LensSample& sample) noexcept
    {
        if (!sample.valid) return;
        ring_[next_] = sample.fovY;
        next_ = (next_ + 1) % kLensSamples;
        if (count_ < kLensSamples) ++count_;
        ++total_;
    }
    bool Known() const noexcept { return count_ >= kLensMinSamples; }
    double FovY() const noexcept
    {
        if (!count_) return 0.0;
        std::array<double, kLensSamples> sorted{};
        std::copy(ring_.begin(), ring_.begin() + count_, sorted.begin());
        std::sort(sorted.begin(), sorted.begin() + count_);
        return count_ % 2 ? sorted[count_ / 2] : 0.5 * (sorted[count_ / 2 - 1] + sorted[count_ / 2]);
    }
    uint64_t Total() const noexcept { return total_; }

private:
    std::array<double, kLensSamples> ring_{};
    uint32_t next_ = 0, count_ = 0;
    uint64_t total_ = 0;
};

// The camera's step in the view space of a camera with focal lengths fx, fy whose depth puts its near plane at
// `nearPlane` (reversed: d = near / Z; standard: d = 1 - near / Z): X_before = R X_now + t. False when the fit is no
// turn at all (no positive determinant).
inline bool CameraStep(const float c[11], bool reversed, double fx, double fy, double nearPlane, double R[3][3], double t[3]) noexcept
{
    if (!c || !(fx > 0.0) || !(fy > 0.0) || !(nearPlane > 0.0)) return false;
    const double infinity = reversed ? 0.0 : 1.0;
    const double h[3][3] = {
        {c[0], c[1], double(c[3]) + double(c[2]) * infinity},
        {c[4], c[5], double(c[7]) + double(c[6]) * infinity},
        {c[8], c[9], 1.0 + double(c[10]) * infinity},
    };
    const double k[3] = {fx, fy, 1.0};
    double a[3][3]{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) a[i][j] = h[i][j] * k[j] / k[i];
    const double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
        + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (!(det > 1e-12) || !std::isfinite(det)) return false;
    const double scale = std::cbrt(det);
    // Gram-Schmidt over the rows: the nearest rotation, near enough for a fit this close to one.
    double r[3][3]{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) r[i][j] = a[i][j] / scale;
        for (int p = 0; p < i; ++p) {
            const double dot = r[i][0] * r[p][0] + r[i][1] * r[p][1] + r[i][2] * r[p][2];
            for (int j = 0; j < 3; ++j) r[i][j] -= dot * r[p][j];
        }
        const double length = std::sqrt(r[i][0] * r[i][0] + r[i][1] * r[i][1] + r[i][2] * r[i][2]);
        if (!(length > 1e-9)) return false;
        for (int j = 0; j < 3; ++j) r[i][j] /= length;
    }
    // The depth's column is K t / (near mu), negated for standard depth (1 / Z = (1 - d) / near).
    const double sign = reversed ? 1.0 : -1.0;
    const double g[3] = {c[2], c[6], c[10]};
    for (int i = 0; i < 3; ++i) {
        t[i] = sign * nearPlane * g[i] / (k[i] * scale);
        for (int j = 0; j < 3; ++j) R[i][j] = r[i][j];
    }
    return std::isfinite(t[0]) && std::isfinite(t[1]) && std::isfinite(t[2]);
}

// Where the camera is and which way it looks, made by adding up its steps (CameraStep) from where it stood when the
// seat started: world from view, so its columns are the camera's right, up and forward.
struct Pose
{
    double r[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    double p[3] = {0, 0, 0};

    // The camera took this step to get from the frame before to this one: X_before = R X_now + t.
    void Step(const double R[3][3], const double t[3]) noexcept
    {
        double next[3][3]{}, moved[3]{};
        for (int i = 0; i < 3; ++i) {
            moved[i] = p[i];
            for (int j = 0; j < 3; ++j) {
                moved[i] += r[i][j] * t[j];
                for (int k = 0; k < 3; ++k) next[i][j] += r[i][k] * R[k][j];
            }
        }
        // Gram-Schmidt over the columns, so a long run of steps stays a rotation.
        for (int j = 0; j < 3; ++j) {
            for (int q = 0; q < j; ++q) {
                const double dot = next[0][j] * next[0][q] + next[1][j] * next[1][q] + next[2][j] * next[2][q];
                for (int i = 0; i < 3; ++i) next[i][j] -= dot * next[i][q];
            }
            const double length = std::sqrt(next[0][j] * next[0][j] + next[1][j] * next[1][j] + next[2][j] * next[2][j]);
            if (!(length > 1e-9)) return;
            for (int i = 0; i < 3; ++i) next[i][j] /= length;
        }
        if (!std::isfinite(moved[0]) || !std::isfinite(moved[1]) || !std::isfinite(moved[2])) return;
        std::memcpy(r, next, sizeof(r));
        std::memcpy(p, moved, sizeof(p));
    }
};

// ---------------------------------------------------------------- MFG Unlock: FSR 2 built into a game's engine
// What its passes' constant buffer says (FidelityFX FSR 2's cbFSR2, MIT). Two layouts have shipped: 2.0's (render size,
// display size, ...) and 2.1's on (render size, largest render size, display size, ...). Both hold the ratio of the two
// sizes right after the vectors' scale, which is what makes the read sure: sizes the caller knows, and that ratio.
struct Fsr2Constants
{
    bool found = false;
    uint32_t layout = 0;                       // 20 or 21; 0: neither, found by the ratio and FSR's own jitter sequence
    uint32_t renderWidth = 0, renderHeight = 0;
    float jitterX = 0.0f, jitterY = 0.0f;      // pixels of the render size
    float scaleX = 0.0f, scaleY = 0.0f;        // stored vector x scale = share of the picture
};
// Whether (x, y) is an offset of FSR's sequence (Halton 2, 3 about 0), whatever way up its axes are.
inline bool Fsr2Jitter(float x, float y) noexcept
{
    for (uint32_t index = 1; index <= 128; ++index)
        if (std::fabs(std::fabs(x) - std::fabs(Halton(index, 2) - 0.5f)) < 2e-5f && std::fabs(std::fabs(y) - std::fabs(Halton(index, 3) - 0.5f)) < 2e-5f)
            return true;
    return false;
}
inline Fsr2Constants ReadFsr2(const float* values, uint32_t floats, uint32_t width, uint32_t height, uint32_t outWidth, uint32_t outHeight) noexcept
{
    Fsr2Constants out;
    if (!values || !width || !height || !outWidth || !outHeight) return out;
    const auto whole = [&](uint32_t at) { uint32_t v = 0; std::memcpy(&v, values + at, sizeof(v)); return v; };
    const auto close = [](float a, float b) { return std::isfinite(a) && std::fabs(a - b) < 2e-3f; };
    const auto take = [&](uint32_t jitter, uint32_t scale, uint32_t renderWidth, uint32_t renderHeight) {
        const float x = values[jitter], y = values[jitter + 1], sx = values[scale], sy = values[scale + 1];
        if (!close(values[scale + 2], float(renderWidth) / float(outWidth)) || !close(values[scale + 3], float(renderHeight) / float(outHeight))) return false;
        if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > 1.0f || std::fabs(y) > 1.0f) return false;
        if (!std::isfinite(sx) || !std::isfinite(sy) || std::fabs(sx) < 1e-5f || std::fabs(sy) < 1e-5f || std::fabs(sx) > 4.0f || std::fabs(sy) > 4.0f)
            return false;
        out.found = true;
        out.renderWidth = renderWidth;
        out.renderHeight = renderHeight;
        out.jitterX = x;
        out.jitterY = y;
        out.scaleX = sx;
        out.scaleY = sy;
        return true;
    };
    struct { uint32_t layout, display, jitter, scale; } const known[]{{21, 4, 16, 18}, {20, 2, 10, 22}};
    for (const auto& k : known) {
        if (floats < k.scale + 4) continue;
        const uint32_t w = whole(0), h = whole(1);
        if (w < 64 || h < 64 || w > width || h > height || whole(k.display) != outWidth || whole(k.display + 1) != outHeight) continue;
        if (take(k.jitter, k.scale, w, h)) {
            out.layout = k.layout;
            return out;
        }
    }
    // An engine's own order: the ratio with the scale before it, and before those an offset that is one of FSR's.
    const uint32_t most = floats < 128u ? floats : 128u;
    for (uint32_t scale = 2; scale + 4 <= most; ++scale) {
        if (!close(values[scale + 2], float(width) / float(outWidth)) || !close(values[scale + 3], float(height) / float(outHeight))) continue;
        for (uint32_t jitter = 0; jitter + 2 <= scale; ++jitter)
            if (Fsr2Jitter(values[jitter], values[jitter + 1]) && take(jitter, scale, width, height)) return out;
    }
    return out;
}

}
