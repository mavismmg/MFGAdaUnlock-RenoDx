#pragma once
// Game inputs (V1.8): a game that ships FSR or XeSS (upscaling or frame generation) but no DLSS hands those runtimes
// its depth, motion vectors, jitter and camera every frame. The tap hooks their entry points and passes each call on,
// read into one shape (Call), to whoever wants it:
//   - the XeMFG host (xess/d3d12_host.cpp): tags the call's depth and vectors for XeFG, as it did with its own hooks
//     before V1.8 (DirectX 12 upscaler calls only);
//   - SceneFeed (scene_feed/live.cpp): composes the frame's generator inputs from the call on the game's list, and may
//     run DLSS in the call's place (Answer::eReplaced: the game's upscaler is then not called).
//
// The runtimes: the FidelityFX API (FSR 3.1, FSR 4; amd_fidelityfx_dx12.dll, amd_fidelityfx_loader_dx12.dll and the
// upscaler module, any module named amd_fidelityfx*dx12* that exports the API), FSR 2.1 / 2.2 (ffx_fsr2_api_x64.dll),
// FSR 3.0 (ffx_fsr3_x64.dll, its upscale), XeSS Super Resolution on DirectX 12 (libxess.dll) and DirectX 11
// (libxess_dx11.dll). The game's own DLSS Super Resolution reaches the same handlers from the NGX hooks
// (OnDlssEvaluate). Modules of the mod's own folders (RTXMFG-*, XeSSMFG, OptiScaler) are never hooked, and nothing is
// hooked while OptiScaler is in the process (it owns these runtimes there).
//
// Frame generation taken over (SetTakeoverQuery): when the game asks the FidelityFX API (a frame-generation swap chain
// description to ffxCreateContext) or XeSS frame generation (xefgSwapChainD3D12CreateContext, then its Init) for the
// swap chain that generates frames, and the feed wants it, the tap makes a plain swap chain through the factory the
// game named, so the feed's DLSS-G seat takes it as it takes any game's chain, and answers every call of the game's on
// that context itself: none reaches AMD's or Intel's runtime. The game's switch for its frame generation turns DLSS-G
// on and off (Present), its depth and vectors are copied on its list as it hands them over (FgCopies), its HUD-less
// image and interface go to DLSS-G, and an interface the game asked the runtime to put over each frame (a UI resource,
// or a present callback) is put over the frame before it is presented (Present).
// A swap chain a game's frame generation made itself (the hooks were placed too late, or the feed did not want it)
// is left to it: InsideFrameGeneration tells the feed while it is being made.
#include "game_inputs_abi.h"
#include "game_inputs_policy.h"
#include <d3d12.h>
#include <dxgi1_6.h>

struct ID3D11Resource;
struct ID3D11DeviceContext;
struct NVSDK_NGX_Parameter;

namespace game_inputs
{
// A resource of the game's in a call, the state it is in at the call, and the part in use (from x, y).
struct Image12
{
    ID3D12Resource* resource = nullptr;
    uint32_t state = 0;                     // D3D12_RESOURCE_STATES
    uint32_t x = 0, y = 0, width = 0, height = 0;
};

// One call of the game's on DirectX 12, as read. Its resources are the game's, valid for the call.
struct Call
{
    Runtime runtime = Runtime::eNone;
    ID3D12GraphicsCommandList* list = nullptr;   // the game's, open: what is recorded on it runs before the call's own work
    Image12 color, depth, motion, output, exposure;   // frame generation inputs: depth and motion only
    float preExposure = 1.0f;
    float jitterX = 0.0f, jitterY = 0.0f;           // pixels of the render size, as the call gives them
    float motionScaleX = 1.0f, motionScaleY = 1.0f; // stored x scale = pixels at motion.width x motion.height
    bool displayMotion = false;                     // the vectors are at the output's size
    bool reset = false;
    bool flagsKnown = false;                        // the context's creation flags were seen
    bool inverted = false, infinite = false, hdr = false, autoExposure = false, jitteredMotion = false;
    float cameraNear = 0.0f, cameraFar = 0.0f, cameraFovY = 0.0f, frameTimeMs = 0.0f;
    // Frame generation inputs with the game's camera (XeFG's matrices, FSR's camera information): this frame's
    // ClipToPrevClip, in live::FeedFrame::camera's form.
    bool cameraKnown = false;
    float camera[11]{};
    uint64_t frameId = 0;
    const void* context = nullptr;              // the runtime's context the call was made on (identity, for the log)
};
// The feed's answer to an upscaler call: not taken, composed (the game's upscaler still runs), or DLSS wrote the
// call's output (the game's upscaler is not called).
enum class Answer : int { eNotTaken = 0, eTaken = 1, eReplaced = 2 };
using CallHandler = Answer (*)(const Call& call) noexcept;
using CallObserver = void (*)(const Call& call) noexcept;
using Wanted = bool (*)() noexcept;
// SceneFeed's handler, and whether it wants the hooks placed (it may act in this process).
void SetFeedHandler(CallHandler handler, Wanted wanted) noexcept;
// The XeMFG host's observer (DirectX 12 upscaler calls before the feed's), and whether it wants the hooks placed.
void SetXemfgObserver(CallObserver observer, Wanted wanted) noexcept;
// The game switched its FidelityFX frame generation on or off on a context the tap passed on (not taken over).
using FgSwitched = void (*)(bool on) noexcept;
void SetFrameGenerationObserver(FgSwitched observer) noexcept;
// A module the tap hooked (or turned down for its version), for the XeMFG host's log (its d3d12_upscaler_hooked and
// d3d12_upscaler_refused stages, which its own hooks wrote before V1.8). Setting the observer replays every event so far,
// so one set after the tap's first discovery misses none.
struct HookEvent
{
    Runtime runtime = Runtime::eNone;
    wchar_t module[64]{};            // the module's file name
    uint16_t major = 0, minor = 0, patch = 0;   // XeSS's version
    bool complete = false;           // FidelityFX API: the dispatch was hooked too
    bool refused = false;            // XeSS of a version the tap does not read
};
using HookObserver = void (*)(const HookEvent& event) noexcept;
void SetHookObserver(HookObserver observer) noexcept;

// XeSS on DirectX 11, and the game's own DLSS there (dlss11input.1): the call's textures (valid for the call) and what the
// upscaler was told. DLSS is never replaced. `inputs` false: the game's DLSS runs, but its depth and vectors can't be
// taken (`why`, a fixed string).
struct Call11
{
    Runtime runtime = Runtime::eXess11;
    bool inputs = true;
    const char* why = "";
    ID3D11Resource* color = nullptr;
    ID3D11Resource* depth = nullptr;
    ID3D11Resource* motion = nullptr;
    ID3D11Resource* output = nullptr;
    uint32_t renderWidth = 0, renderHeight = 0, outputWidth = 0, outputHeight = 0;
    uint32_t motionWidth = 0, motionHeight = 0;
    float jitterX = 0.0f, jitterY = 0.0f, motionScaleX = 1.0f, motionScaleY = 1.0f;
    bool reset = false, flagsKnown = false, inverted = false, hdr = false;
    uint32_t depthFormat = 0, motionFormat = 0;   // DXGI_FORMAT, for the log (DLSS only)
};
using Call11Handler = Answer (*)(const Call11& call) noexcept;
void SetFeedHandler11(Call11Handler handler) noexcept;
// V1.8.1: the game's XeSS on Vulkan (game_inputs_vk.h). Its module is only looked for once a handler is set.
struct CallVk;
void SetFeedHandlerVk(void (*handler)(const CallVk& call) noexcept) noexcept;

// The game's DLSS Super Resolution evaluation (ampere_backend.cpp's NGX hooks), for the feed. DLSS is never replaced.
// An evaluation made while this thread is inside one of the tap's hooks or in the feed's own work (OwnWork), or one
// Streamline makes (a frame of its modules on the stack: in a feed game the seat's, its DLSS and its DLSS-G worker
// thread), is the mod's own, not the game's, and is not read. Textures the parameters name are checked to be textures
// still before anything is read from them.
void OnDlssEvaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* parameters) noexcept;
// dlss11input.1: the same on DirectX 11, right before the game's DLSS runs. The seat evaluates on DirectX 12 only, so an
// evaluation here is the game's. Nothing is read beside OptiScaler, which runs the game's upscaler itself.
void OnDlssEvaluate11(ID3D11DeviceContext* context, const NVSDK_NGX_Parameter* parameters) noexcept;

// The feed's own work on this thread (its frame, its DLSS, the events it runs DLSS at): every call the tap's hooks see
// meanwhile passes straight through, and OnDlssEvaluate reads none. Without it the feed's DLSS, evaluated through
// NGX, came back as a "game's DLSS call" and was composed and evaluated again inside itself (gameinputs.1 in KSP2,
// 5 Dec: DLSS released mid-frame, a GPU fence timeout, the game down).
struct OwnWork
{
    OwnWork() noexcept;
    ~OwnWork() noexcept;
    OwnWork(const OwnWork&) = delete;
    OwnWork& operator=(const OwnWork&) = delete;
};

// Places hooks on modules loaded since the last call (worker threads, and the feed at device creation; never under the
// loader lock). Nothing is hooked while no subscriber wants it.
void Discover() noexcept;

// ---- frame generation taken over
// Whether the feed takes over a frame-generation context on `device` now (TakeoverRefusal's reason when not).
using TakeoverQuery = bool (*)(ID3D12Device* device, const char*& why) noexcept;
void SetTakeoverQuery(TakeoverQuery query) noexcept;
// True while this thread is inside a game's frame-generation runtime making or wrapping a swap chain the tap did not
// take over (the hooks saw the call, or the stack runs through such a runtime's module): the chain is the runtime's.
bool InsideFrameGeneration() noexcept;
// Whether `chain` (the object behind the menu's proxy, or the proxy: either is compared) is one the tap made for a
// taken-over context, and which runtime's.
Runtime TakenOver(IDXGISwapChain* chain) noexcept;

// What the present of a taken-over chain gets (Present).
struct Interface
{
    // The interface over the frame: a texture (straight or premultiplied alpha), or the game's callback that draws it.
    ID3D12Resource* texture = nullptr;
    uint32_t textureState = 0;
    bool premultiplied = false;
    // FidelityFX present callback: called with the HUD-less frame as the current back buffer and the back buffer as the
    // output (abi::ffx::CallbackFrameGenerationPresent).
    abi::ffx::PresentCallback callback = nullptr;
    void* callbackContext = nullptr;
    ID3D12Device* device = nullptr;
};
struct FgFrame
{
    Runtime runtime = Runtime::eNone;
    bool enabled = false;               // the game's switch for its frame generation
    // The frame's depth and vectors copied as the game handed them over (FgCopies' textures, NON_PIXEL_SHADER_RESOURCE
    // once the game's list ran), and how to read them. False: none for this frame.
    bool inputs = false;
    ID3D12Resource* depth = nullptr;
    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;   // the copy's (typeless family of the game's)
    uint32_t depthWidth = 0, depthHeight = 0;
    ID3D12Resource* motion = nullptr;
    DXGI_FORMAT motionFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t motionWidth = 0, motionHeight = 0;
    Call call;                          // the rest of what was handed over (its resources point at the game's)
    // The HUD-less image the game handed over (the game's resource, valid until the present, in `hudlessState`).
    ID3D12Resource* hudless = nullptr;
    uint32_t hudlessState = 0;
    Interface ui;
};
// At the present of a taken-over chain, on the presenting thread: what the game handed over for this frame. `list` is
// the feed's open list on the presenting queue: copies of inputs the game handed over valid until the present are
// recorded on it. False: the chain is not taken over.
bool Present(IDXGISwapChain* chain, ID3D12GraphicsCommandList* list, FgFrame& out) noexcept;

// ---- for the menu and the log
struct Status
{
    uint32_t hooked = 0;                 // modules hooked
    uint64_t calls[kRuntimes]{};         // calls read, per runtime
    uint64_t replaced = 0;               // upscaler calls DLSS took the place of
    uint64_t refused = 0;                // calls that could not be read (an unknown layout, a resource that is no texture)
    Runtime last = Runtime::eNone;       // the runtime of the last call read
    uint32_t takenOver = 0;              // frame-generation contexts taken over
    const char* takeoverWhy = "";        // the last reason one was not
    bool gameFrameGeneration = false;    // a context the tap passed on has the game's frame generation on
};
Status Snapshot() noexcept;
}
