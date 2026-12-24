#pragma once
// SceneFeed live (V1.8): frame generation for games that hand over no depth and no motion vectors.
//
// The feed is the integration the game never had. Observers (live_d3d12.h, live_d3d11.h) find the game's depth and
// velocity targets while it renders; the composer (live_compose.h) proves how the velocity texture is encoded against
// the presented image and writes generator-ready depth and motion vectors; a seat presents:
//   - XeMFG: the existing XeFG host (xess/d3d12_host), which takes the frames as its lowest-ranked input source;
//   - DLSS-G: a Streamline the mod starts itself (seat_dlssg.h).
// A DirectX 11 game gets a DirectX 12 presentation chain through the bridge (live_bridge.h).
//
// DLSS Super Resolution / DLAA (V1.8) rides on the DLSS-G seat's Streamline: the frame the game finished is its input,
// with the feed's depth and proven vectors, and what it writes is what is presented. The same size in and out is
// DLAA; a DirectX 11 game set to a smaller size than its window is upscaled to the window. While it runs the
// observers move the game's viewport by a sub-pixel offset each frame (jitter), which no game without an upscaler
// does on its own.
//
// Settings, [SceneFeed] in RTX40MFG-UI.ini in MFG-Unlocker beside the game (read once):
//   Enabled=1            the feed (on by default in test builds)
//   Generator=auto       auto | dlssg | xemfg. auto: XeMFG when XeMFG standalone is switched on, else DLSS-G where
//                        it can run
//   Motion=auto          auto: zero vectors until a decoding is proven | zero: always zero vectors | proven: no
//                        generation until proven
//   Depth=scene          scene | blank (a flat far plane)
//   BridgeD3D11=1        DirectX 11 games get the DirectX 12 presentation chain
//   BridgeVulkan=1       V1.8.1: so do Vulkan games, and DirectX 8 and 9 games on DXVK (vulkan_front.h). Read at start
//   ObserveVulkan=1      V1.8.1: and their depth and motion vectors are looked for where the game hands an upscaler none
//                        (vulkan_observer.h). Read at start
//   D3D12=1              DirectX 12 games are observed and fed
//   Force=0              feed even when the game ships an upscaler or frame generation of its own
//   Trace=1              a status line in the log every few seconds
//   StreamlinePath=      folder with the player's Streamline files (default: RTXMFG-Streamline beside the mod)
// Read again while the game runs (the menu writes them):
//   Dlss=1               DLSS Super Resolution / DLAA on the finished frame (needs sl.dlss.dll and nvngx_dlss.dll in
//                        the Streamline folder, and the DLSS-G seat)
//   FrameGeneration=1    0: DLSS or DLAA alone, with DLSS-G off (the DLSS-G seat only)
//   DlssMotion=proven    proven: only on vectors the audit proved | any: also on zero vectors (smears in motion)
//   Jitter=1             sub-pixel viewport jitter while DLSS runs
//   JitterFlipX=0, JitterFlipY=0   the jitter's sign as DLSS is told it, per axis (for telling a convention fault)
//   Flip=auto            which way up the scene's depth is read. auto: as the proven velocity reading says, else as
//                        the image's edges say, else as stored | on: rows mirrored | off: as stored. Some engines draw
//                        the scene upside down and turn the picture over at the end (Unity on Direct3D: Subnautica)
//   OptiDlssMode=auto    on the OptiScaler seat, auto follows the host ratio (using DlssMode for the host quality)
//                        or select a fixed mode below, without changing the host's global override.
//   OptiUpscaleOnly=0    set to 1 before launch to send SceneFeed to OptiScaler's NGX input with FG input/output None.
//                        Auto uses DlssMode on this route. A selected Plugin FG input still takes precedence.
//   DlssMode=game        game | dlaa | quality | balanced | performance | ultra_performance. game: the game's own
//                        resolution decides (DLAA at its window's size, upscaling below it). The others: a DirectX 11
//                        game behind the bridge is asked for the mode's share of its window where the feed knows how
//                        (a Unity game, scene_feed/unity_screen.h), and again if it leaves that size, up to three
//                        times per mode and window size; DLSS upscales it back to the window. A DirectX 12 game
//                        presents at its own size: DLAA only.
//                        In a Unity game (V1.8 alpha.4) a command buffer on the main camera calls the feed when the
//                        scene is finished (the scene event, live_bridge.h SceneEvent): DLSS runs there on the scene
//                        alone, writes the window-sized image into the back buffer, and the interface the game then
//                        draws into its smaller screen texture is drawn at the window's size, which is what Unity's
//                        own stretch of its frame over the back buffer then reads (live_d3d11.h OpenRedirect)
//   LayerView=off        layerview.1: off | depth | motion | check | grid. What the generator is given, drawn over the
//                        frame (scene_feed/layer_view.h says what each shows): the depth, the motion vectors, the vectors
//                        checked against how the picture moved, or all of them beside the picture. The menu's Advanced
//                        section writes it
//   LayerViewOpacity=100 the view's opacity over the frame, 10 to 100 percent (the grid is always opaque)
//   LayerViewHudless=1   while the view is drawn the DLSS-G seat gets the frame from before it as its HUD-less image, so
//                        the view stands still in generated frames; 0: it is generated with the frame (an A/B)
//   MipBias=auto         mipbias.1: the texture mip bias while DLSS upscales (Quality to Ultra Performance; never DLAA,
//                        OptiScaler's route, a game's own upscaler or an Unreal Engine game, which biases its own).
//                        auto: log2(render width / output width), the detail textures have at the output size | sharp:
//                        one mip level more, NVIDIA's DLSS guide's value | off | a number from -3 to 0. Added to the
//                        game's own bias on the samplers scene_feed/mip_bias_policy.h takes for a material's. DirectX 11:
//                        at each sampler's next bind; DirectX 12: as the game makes or copies its samplers
// The census ([SceneFeed] Census=1) and the live feed never run together; the census wins.
#include "live_policy.h"
#include "live_types.h"
#include <dxgi1_6.h>

namespace scene_feed::vulkan_front { struct Request; }
struct VkSwapchainKHR_T;   // VkSwapchainKHR is a pointer to it (vulkan_core.h)

// optiscaler_plugin.h "FG input"
struct OptiFgAttach;
struct OptiFgPresent;
struct OptiFgFrame;

namespace scene_feed::live
{
const live_policy::Settings& Config() noexcept;
// Whether the feed may act in this process. A verified OptiScaler plugin uses
// either the selected FG input or explicitly requested NGX-only upscaling.
bool Wanted() noexcept;
// MFG Unlock: DLSS Super Resolution of the game's own, beside it or loaded.
bool GameHasDlss() noexcept;
// Whether the calls a game makes to its own upscaler may feed it ([SceneFeed] GameInputs).
bool GameInputsWanted() noexcept;
// Registers the answer to NGX's question whether it may take the cached DLSS models (model_override_policy.h). Only
// stores pointers, so DllMain may call it.
void AnswerModelOverride() noexcept;
// A DirectX 11 game just looked up NGX's Init and calls it next: the read hook goes in if the answer would be ours.
void BeforeNgxD3D11Init() noexcept;
// Published after provider negotiation, without file I/O or device work under the loader lock.
void OptiPluginReady() noexcept;
bool OptiUpscaleOnly() noexcept;
// Why not, for the log and the menu ("" when wanted).
const char* Refusal() noexcept;

// ---- creation: called by the menu's DXGI layer and the device gateways
// A DirectX 12 device the game created (D3D12CreateDevice gateway).
void OnDeviceD3D12(IUnknown* device) noexcept;
// The game took an adapter from the menu's DXGI factory (d3d12taa.1), or its executable looked a D3D12 entry up by
// ordinal (V1.8.1: Unreal Engine 5's delay-loaded runtime): a game whose D3D12CreateDevice no gateway sees
// (it links it in its import table) makes its device next, and the DirectX 12 observer watches for it
// (live12::WatchDeviceCreation), so its hooks see the game's root signatures and pipelines being made.
void OnAdapterEnumerated() noexcept;
// The seat that should take a DirectX 12 game's chain created on `queue` (eNone: the feed does not serve it).
live_policy::Seat SeatForD3D12(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc) noexcept;
// A DirectX 11 game's chain. True: *chain is the bridge's chain for the game and hr is S_OK. False: the caller
// creates the chain as before.
// `factory` is the factory beneath the menu's proxy, or null: the device's own.
bool CreateD3D11(IDXGIFactory* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain** chain, HRESULT& hr) noexcept;
// Whether CreateD3D11 would try the bridge for a chain created now (for D3D11CreateDeviceAndSwapChain, which then
// creates the device first and the chain after it).
bool WouldBridgeD3D11() noexcept;
// Inside CreateD3D11's bridge: the seat the presentation chain being created belongs to.
live_policy::Seat PendingSeat() noexcept;
// V1.8.1, a Vulkan game. Whether its chains would go through the bridge, decided once, when the game makes its instance:
// the instance and the device are prepared for it then. False under the loader lock (and not remembered).
bool VulkanPrepared() noexcept;
// The game's chain. True: *chain is the front's. False: the caller creates it as before, after vulkan_front::GiveBack.
bool CreateVulkan(const vulkan_front::Request& request, VkSwapchainKHR_T** chain) noexcept;
// MFG Unlock: the helper of a 32-bit game (game32/serve64.cpp): the seat its chain gets (eNone: `why`), asked again
// after that one failed to start; and set around the making of the chain.
live_policy::Seat RemoteSeat(const char*& why) noexcept;
void RemoteCreating(live_policy::Seat seat) noexcept;

// ---- the presentation chain (a DirectX 12 game's own, or the bridge's): `chain` is the object behind the menu's
// proxy, the one Present is forwarded to.
// Around the forwarded Present, for a real present only. BeforePresent runs before the menu draws and before the
// XeMFG host's own BeforePresent. `queue` is the chain's presenting queue and `seat` what the chain is right now
// (eXemfg: the XeMFG host's chain; eDlssg: the private Streamline's; eNone: a plain chain). The feed attaches to
// the chain on its first present with a seat, follows a chain that changes seat (the menu's live XeMFG switch), and
// lets go when the seat is eNone.
void BeforePresent(IDXGISwapChain* chain, IUnknown* queue, live_policy::Seat seat) noexcept;
// d3d12dlss.1: right before BeforePresent, on a chain that presents larger than the game renders (the menu's proxy gives
// the game buffers of its own size and stretches each frame over the chain's buffer; overlay_dxgi_proxy.cpp): the
// game's frame, in D3D12_RESOURCE_STATE_PRESENT, for the audit and for DLSS to upscale into the chain's buffer. Null
// means the game renders into the chain's own buffers. For an HDR conversion only the fence is
// handed over. An image with no fence means a failed copy, so neither buffer may be used.
void PresentImage(IDXGISwapChain* chain, const SceneColor* image) noexcept;
// optigaps.1: the menu's proxy over OptiScaler's DirectX 12 chain can keep that chain at its display's size while the game
// renders smaller (its own buffers, as d3d12dlss.1 does for the DLSS-G seat's chain), so the feed may ask an engine for a
// smaller size on OptiScaler's route too. False (or the proxy letting go): it cannot.
void ScaledChain(IDXGISwapChain* chain, bool capable) noexcept;
void AfterPresent(IDXGISwapChain* chain, HRESULT result) noexcept;
// A partial update is never a full source image or a valid temporal predecessor.
void PartialPresent(IDXGISwapChain* chain) noexcept;
// Before and after a buffer or fullscreen change. A failed drain defers the change.
bool Resizing(IDXGISwapChain* chain) noexcept;
void Resized(IDXGISwapChain* chain, HRESULT result) noexcept;
// The menu's proxy is letting go of the chain.
void Detach(IDXGISwapChain* chain) noexcept;
// layerview.1: the chain's colour space was set (SetColorSpace1 through the menu's proxy succeeded): an HDR10 chain gets
// the layer view's colours in PQ.
void ColorSpace(IDXGISwapChain* chain, DXGI_COLOR_SPACE_TYPE space) noexcept;
bool Serves(IDXGISwapChain* chain) noexcept;

// ---- from the observers: the frame's first draw or submission (the DLSS-G seat's markers).
void FirstSubmit() noexcept;

// ---- OptiScaler's FG input (live_opti.h, V1.8 optiinput.1): OptiScaler presents and generates, the feed hands
// each present's depth, motion vectors and camera over. Only while Wanted() says OptiScaler selected the input; the
// feed is then never bridged and starts no Streamline of its own. Each call takes the feed's lock.
namespace opti
{
// Before OptiScaler makes its FG swap chain for a DirectX 11 (else 12) game: whether the feed can serve it; `why`
// (UTF-8, `whySize` bytes) when not.
bool Available(bool d3d11, char* why, size_t whySize) noexcept;
// At the FG swap chain's first present.
bool Attach(const OptiFgAttach& attach) noexcept;
// DirectX 11 games: the start of the game's present (live_opti::FrameEnd11).
void FrameEnd() noexcept;
// Before OptiScaler's generator dispatches the present: the feed's frame is recorded and submitted on OptiScaler's
// queue and `frame` filled. False: nothing for this present (OptiScaler keeps its frame generation as it is).
bool Frame(const OptiFgPresent& present, OptiFgFrame& frame) noexcept;
void Presented(const OptiFgPresent* present, int32_t result) noexcept;
// Around the FG swap chain's ResizeBuffers: done false before (the queue is drained, history goes), true after.
void Resize(bool done, int32_t result) noexcept;
void Detach(uint32_t reason) noexcept;
// The route is OptiScaler's FG input (the gate said so): the menu proxy's bridge and seats stay out.
bool Route() noexcept;
// optigaps.1: OptiFgOption_* for the swap chain OptiScaler is making or resizing: KeepFp16 with [SceneFeed] Hdr10=0,
// OutputAtWindow with ScaleOutput and Dlss on (as behind the bridge, Request::outputAtWindow). No lock.
uint32_t Options() noexcept;
}

// ---- for the menu and the log
struct Status
{
    bool wanted = false;
    const char* refusal = "";            // why the feed is off for this process
    const char* refusalFile = "";        // the file beside the game that keeps it off, relative to the game's folder
                                         // (UTF-8), while the game has loaded no Streamline; else ""
    live_policy::FeedState state = live_policy::FeedState::eOff;
    live_policy::Seat seat = live_policy::Seat::eNone;
    const char* seatWhy = "";            // live_policy::ChooseSeat's reason
    const char* dlssgFilesWhy = "";      // before the seat started: what its files lack (seat_dlssg::Available), or ""
    const char* dlssgStartWhy = "";      // the step its start failed at (seat_dlssg::Status::why), or ""
    bool bridged = false;                // DirectX 11 or Vulkan game on the DirectX 12 presentation chain
    bool vulkan = false;                 // and it is a Vulkan one (or on DXVK)
    bool depth = false;                  // scene depth reaches the generator
    bool depthEmpty = false;             // the game keeps a depth target it never writes to: a 2D game (DepthContents)
    bool reversedKnown = false, reversed = false;
    live_policy::MotionSource motion = live_policy::MotionSource::eNone;
    live_policy::AuditState audit = live_policy::AuditState::eLearning;
    uint32_t auditPairs = 0;
    double auditRatio = 0.0;             // best hypothesis' cost over "nothing moved" (lower is better)
    char decoding[32]{};                 // live_policy::DescribeHypothesis of the proven or leading hypothesis
    uint32_t width = 0, height = 0;      // size of the depth and motion vectors fed
    uint64_t fedFrames = 0;
    // DLSS Super Resolution / DLAA.
    live_policy::DlssState dlss = live_policy::DlssState::eOff;
    live_policy::DlssQuality dlssQuality = live_policy::DlssQuality::eNone;
    const char* dlssWhy = "";            // why it is not running: the gate's reason, or the seat's ("missing_sl.dlss.dll")
    // gameinputs.6: what its vectors are on this frame: the game's, the picture camera's (ePicture, the menu says so), ...
    live_policy::DlssMotion dlssMotion = live_policy::DlssMotion::eNone;
    uint32_t dlssRenderWidth = 0, dlssRenderHeight = 0, dlssOutputWidth = 0, dlssOutputHeight = 0;
    uint64_t dlssFrames = 0;             // frames presented from its output
    bool dlssSwitch = true;              // [SceneFeed] Dlss as last read
    bool frameGenerationSwitch = true;   // [SceneFeed] FrameGeneration as last read
    bool jitterSwitch = true;            // [SceneFeed] Jitter as last read
    bool jitter = false;                 // the frame's depth was drawn with an offset
    bool jitterGivenUp = false;          // frames kept arriving drawn with two offsets: DLSS runs without jitter
    // mipbias.1: the texture mip bias ([SceneFeed] MipBias as last read), in hundredths of a mip level: the one the
    // observer holds and the one wanted this frame (they differ while a change settles), why (mip_bias::WhyName),
    // whether the game is a DirectX 12 one (its samplers take a new bias only as it writes them), and whether the
    // observer's sampler hooks are placed.
    mip_bias::Setting mipBiasSetting;
    int32_t mipBiasCenti = 0, mipBiasWanted = 0;
    const char* mipBiasWhy = "";
    bool mipBiasD3D12 = false;
    bool mipBiasHooked = false;
    // The DLSS mode the menu picked ([SceneFeed] DlssMode) and where it stands (live_policy::PlanResolution).
    live_policy::DlssMode dlssMode = live_policy::kDefaultDlssMode;
    // gameprofile.7: the frame rate this game's speed is right up to (0: it has none), [SceneFeed] GameSpeed as last read,
    // and the mod that sees to the speed already ("": none).
    uint32_t gameSpeedFps = 0;
    bool gameSpeedSwitch = true;
    const char* gameSpeedMod = "";
    const char* resolutionWhy = "";      // PlanResolution's code: game_decides, at_mode, asking, asked, game_sets_resolution...
    uint32_t resolutionWidth = 0, resolutionHeight = 0;   // the mode's size in the window (0: none)
    bool unityRuntime = false;           // a Unity scripting runtime is loaded: the feed can ask the game itself
    const char* unityWhy = "";           // unity_screen::Last().why: "" when the last ask reached SetResolution
    // V1.8 game inputs (game_inputs/game_inputs.h): the runtime (game_inputs::Runtime) whose call fed this frame (0: the
    // feed's own capture), the game's calls taken so far and DLSS runs in their place, and a frame generation of the
    // game's taken over on this chain (its runtime, 0: none) with the game's switch for it.
    uint32_t gameInput = 0;
    // The runtime whose own quality setting sets the size DLSS works at (0: the menu's DLSS mode does): while a game's
    // upscaler (or frame generation) call feeds the generator, the feed leaves the game's resolution alone, so the menu
    // hides its DLSS mode and points at the game's setting. Steady over the frames between calls (kGameRecentFrames).
    uint32_t gameResolution = 0;
    bool engineResolution = false;           // the game's engine takes an internal resolution from the feed, whatever the mode
    uint64_t gameCalls = 0, gameReplaced = 0;
    uint32_t gameFrameGeneration = 0;
    bool gameFrameGenerationOn = false;
    // layerview.1 ([SceneFeed] LayerView, layer_view.h): the view as last read and its opacity, whether it was drawn on
    // the last frame (layerViewWhy: why not), and whether the DLSS-G seat keeps it still in generated frames.
    live_policy::LayerView layerView = live_policy::LayerView::eOff;
    uint32_t layerViewOpacity = live_policy::kLayerViewOpacityMax;
    bool layerViewDrawn = false, layerViewSteady = false;
    const char* layerViewWhy = "";
    // optigaps.1, OptiScaler's route: what upscales the feed's DLSS frames ("" before its first call), the game's own
    // upscaler running through OptiScaler (the feed's DLSS stands down), OptiScaler's FG output set to none (frames
    // presented without generation), and OptiScaler's chain kept at the window's size while the game renders smaller.
    char optiUpscaler[64]{};
    bool optiUpscalerOffered = false;
    live_policy::DlssMode optiDlssMode = live_policy::DlssMode::eGame;
    double optiRatio = 0.0; // settled target ratio, not proof of the game's actual render size
    bool optiD3D11 = false;
    bool optiGameUpscales = false;
    bool optiWithoutFg = false;
    bool optiOutputAtWindow = false;
    // The generator's vertical field of view (degrees) and where it came from: "set", "game", "estimate", "stand-in".
    float generatorFovDegrees = 0.0f;
    const char* generatorFovSource = "";
};
Status Snapshot() noexcept;
}
