#pragma once
// SceneFeed live, DLSS-G seat: the Streamline integration the game never had.
//
// The mod starts a Streamline of its own (the player's NVIDIA-signed files in a folder beside the mod; nothing is
// bundled) and feeds it what a Streamline game feeds it: a frame token, common constants, depth and motion-vector
// tags, Reflex/PCL markers, and DLSS-G options. Because it is the first sl.interposer.dll the process loads, the
// mod's own Streamline hooks (patcher.cpp HostInterposer) adopt it as "the game's": the multiplier unlock, the RTX 30
// route and the menu's frame-generation controls apply to it as they do to a game's integration. The seat therefore
// asks for plain DLSS-G (on, one generated frame) and leaves the multiplier to those hooks.
//
// Streamline is used the way its manual-hooking guide prescribes: native interfaces everywhere except swap chain
// creation (the upgraded factory) and command queue creation (the upgraded device). One slInit per process.
#include "live_policy.h"
#include "live_types.h"
#include <dxgi1_6.h>

namespace scene_feed::seat_dlssg
{
// Whether the seat can be tried: sl.interposer.dll is in the folder, and the plug-ins and the DLSS-G model are in the
// folder or, with [SceneFeed] DriverFiles on (the default, slota.1), in NVIDIA's driver cache; the model may also be
// the driver's own (slota.2). No library is loaded. With the plug-ins nowhere, the first call that is not under the
// loader lock starts NVIDIA's updater for them (once per process), and later calls follow it.
// `why` names what is missing ("no_folder", "missing_sl.interposer.dll", "driver_files_downloading",
// "driver_files_downloaded" (restart to use them), "driver_files_not_downloaded", and with DriverFiles=0
// "missing_sl.dlss_g.dll", ...).
bool Available(const char*& why) noexcept;
// The seat can be tried, its folder holds no DLSS-G model, and NVIDIA's cache has one.
bool ModelFromCache() noexcept;
// Registers the filter that answers NGX's reads of the NVIDIA app's DLSS override (model_override_policy.h). While the
// seat starts, for the models its folder lacks. Outside that, for DLSS-G alone and only where `game` says so: a game with
// DLSS of its own starts NGX before the seat does, and NGX keeps the first model a process loads for a feature. Never
// for DLSS there: such a game keeps the version it ships. Only stores pointers.
void AnswerModelOverride(bool (*game)() noexcept) noexcept;
// Places the read hook that filter needs, for a game about to start NGX itself where nothing else does.
void PrepareModelOverride() noexcept;
// The folder searched: [SceneFeed] StreamlinePath, else "RTXMFG-Streamline" beside the mod's DLL, else beside the
// game's executable.
const wchar_t* Folder() noexcept;
// Only after the private interposer is loaded. A game-loaded interposer at the selected path is still foreign.
bool OwnsRuntime(HMODULE module, const wchar_t* name) noexcept;

// A DirectX 12 device the game created, seen when D3D12CreateDevice returned. Nothing of Streamline is loaded here:
// only ID3D12Device::CreateCommandQueue of the device's class is hooked (once per class). A game often creates
// devices it throws away (adapter and feature probes); the device that creates a DIRECT command queue is the one it
// renders with. So before the first DIRECT queue is created on a watched device while the seat has not started,
// `ask(device)` runs on the creating thread and may call Start(device, true, ...). After that, queues of the device
// the seat started on are created through Streamline's device proxy (the game receives the native queue); queues of
// any other device are created as before.
using FirstQueue = void (*)(ID3D12Device* device) noexcept;
void WatchDevice(ID3D12Device* device, FirstQueue ask) noexcept;

// Starts the private Streamline on `device` (native), once per process: loads sl.interposer.dll from the folder,
// slInit (D3D12, manual hooking, frame-based tagging; DLSS-G, Reflex, PCL), slSetD3DDevice, the DLSS-G support
// check for the device's adapter, Reflex low-latency mode. `gameDevice`: the device is the game's own, so its
// ID3D12Device::CreateCommandQueue is routed through Streamline's device proxy from now on (the game still receives
// the native queue). False: the seat is unavailable for this process and `why` names the step.
bool Start(ID3D12Device* device, bool gameDevice, const char*& why) noexcept;
bool Started() noexcept;
ID3D12Device* Device() noexcept;   // the native device Start was given; null before

// A queue created through Streamline's device proxy for the caller's own use (the bridge). `native` receives the
// native queue; Streamline's proxy is kept for the chain's creation.
HRESULT CreateQueue(const D3D12_COMMAND_QUEUE_DESC& desc, ID3D12CommandQueue** native) noexcept;
// What to hand the upgraded factory's swap chain creation for this presenting queue: Streamline's proxy when the
// queue was created through it, else the queue itself (Streamline accepts a native queue).
IUnknown* CreationQueue(IUnknown* queue) noexcept;

// MFG Unlock. DLSS-G presents on a queue it creates itself, on the native device, while it creates the swap chain.
// ReShade leaves a chain alone whose queue it did not wrap, so there was no panel, shortcut or overlay in the game.
// While one of these lives, the DIRECT queues this thread creates on the seat's device are made by the device the
// game's queue came from (ReShade's wrapper), and Wrapped() names that wrapper for a native queue made so.
class PresentQueues
{
public:
    explicit PresentQueues(IUnknown* gameQueue) noexcept;
    ~PresentQueues();
    PresentQueues(const PresentQueues&) = delete;
    PresentQueues& operator=(const PresentQueues&) = delete;
    // `queue` itself when it was not made here.
    static IUnknown* Wrapped(IUnknown* queue) noexcept;
    // The hook's side: a queue made by the wrapper. False: create it as it would have been.
    static bool Create(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* desc, ID3D12CommandQueue** native) noexcept;

private:
    struct Made { ID3D12CommandQueue* native; ID3D12CommandQueue* wrapped; };   // one reference to `wrapped`
    ID3D12Device* device_ = nullptr;
    Made made_[4]{};
    size_t count_ = 0;
    bool creating_ = false;
    PresentQueues* outer_ = nullptr;
};
// slUpgradeInterface on a DXGI factory. True: *factory is Streamline's proxy over the one passed in, with one
// reference that is the caller's; the proxy holds a reference of its own on the factory passed in, and the caller
// still owns the reference it came with. False: *factory is unchanged.
bool UpgradeFactory(IDXGIFactory2** factory) noexcept;

// The chain Streamline returned for the game's window is the feed's from now on (not owned: the menu's proxy holds
// it). Released before the proxy lets go of it.
void ChainCreated(IDXGISwapChain* streamlineChain, uint32_t width, uint32_t height) noexcept;
void ChainReleased() noexcept;

// Per frame, on the presenting thread.
// The frame's first draw or submission: simulation end and render-submit start markers.
void FirstSubmit() noexcept;
// Before the present: the frame's token, common constants and tags, then render-submit end and present start.
// `frame` null means no inputs this frame (DLSS-G is then held off). `list` is the feed's open list on the
// presenting device, executed before the present. `off`: the player turned generation off, so DLSS-G lets go of its
// memory too.
void BeforePresent(ID3D12GraphicsCommandList* list, const live::FeedFrame* frame, bool off = false) noexcept;
// The feed's recording failed to close or could not be fenced. Invalidate any tags already sent on this token.
void SubmissionFailed() noexcept;
// After the present returned: present end, then the Reflex sleep and simulation start of the next frame.
void AfterPresent(HRESULT result) noexcept;
// DLSS-G goes off before the chain's buffers or fullscreen state change, and comes back on its own afterwards.
void Resizing() noexcept;
void Resized(uint32_t width, uint32_t height) noexcept;

// ---- DLSS Super Resolution / DLAA (V1.8), through the same Streamline.
// Optional: it needs sl.dlss.dll and nvngx_dlss.dll, from the driver cache with the other plug-ins or in the folder. Before the seat
// started this says whether those two files are there; once it started, whether Streamline loaded the feature and
// reports it supported on the device. With the model nowhere, NVIDIA's updater fetches it into the driver cache
// (alpha.43) and DLSS runs from the next launch. `why` names what is missing ("missing_sl.dlss.dll",
// "dlss_downloading", "dlss_downloaded" (restart to use it), "dlss_not_downloaded", "dlss_unsupported_0x..").
bool DlssAvailable(const char*& why) noexcept;
live_policy::RenderRange RenderLimits(live_policy::DlssQuality quality, uint32_t width, uint32_t height, bool hdr) noexcept;

struct Upscale
{
    // The image DLSS reads, the D3D12_RESOURCE_STATES it is in (it is left in it), and how much of it is the picture.
    ID3D12Resource* color = nullptr;
    uint32_t colorState = 0;
    uint32_t colorLeft = 0, colorTop = 0;
    uint32_t renderWidth = 0, renderHeight = 0;
    // Where DLSS writes: a texture that allows unordered access, in D3D12_RESOURCE_STATE_UNORDERED_ACCESS (left in
    // it), at least the output size.
    ID3D12Resource* output = nullptr;
    uint32_t outputWidth = 0, outputHeight = 0;
    live_policy::DlssQuality quality = live_policy::DlssQuality::eNone;
    bool hdr = false;                  // the image holds scene-referred values (a float back buffer)
};
// Per frame, on the presenting thread, before BeforePresent: the frame's common constants (with `frame`'s jitter and
// reset), the depth, motion-vector, input and output tags, DLSS options when they changed, and the evaluation,
// recorded into `list` (the feed's open list). True: `output` holds the frame once the list ran. Whatever was bound
// on the list (descriptor heaps, root signatures, pipeline state) is undefined afterwards. `frame` must be the one
// BeforePresent is then given.
bool Evaluate(ID3D12GraphicsCommandList* list, const live::FeedFrame& frame, const Upscale& upscale) noexcept;
// DLSS is not wanted any more (the switch, or the chain went): its options go to off and its resources are freed.
// Only once every list an evaluation was recorded into has finished on the GPU.
void ReleaseDlss() noexcept;
// MFG Unlock: the DLSS options go to Streamline again on the next frame (another preset was chosen).
void ResendDlssOptions() noexcept;

struct Status
{
    bool started = false;
    bool supported = false;
    bool on = false;                 // DLSS-G asked on for the frames being presented
    uint32_t statusBits = 0;         // sl::DLSSGStatus last reported
    uint32_t presented = 0;          // numFramesActuallyPresented last reported
    uint32_t maxGenerated = 0;       // numFramesToGenerateMax last reported
    uint64_t tagged = 0;             // frames tagged so far
    const char* why = "";            // the step that failed, when not started
    bool dlssReady = false;          // DLSS Super Resolution can be evaluated
    const char* dlssWhy = "";        // why not
    uint64_t dlssEvaluated = 0;      // evaluations recorded so far
    uint32_t dlssFailures = 0;       // evaluations Streamline refused
    uint64_t dlssOutOfVram = 0;      // of the evaluations done, those Streamline answered eWarnOutOfVRAM (the VRAM budget used up)
    // Frames whose constants carried the composer's fitted camera motion as ClipToPrevClip (live::FeedFrame::camera),
    // a camera standing still (no fit, or [SceneFeed] GeneratorCamera=0), or standing still because the fit had no
    // inverse; and the fitted frames' ages (frames between the fit and the frame) added up.
    uint64_t cameraFitted = 0, cameraStill = 0, cameraRefused = 0, cameraAges = 0;
    // The rest of the generator's camera (camfov.1): the vertical field of view in the last frame's constants and
    // where it came from ("estimate", "stand-in", "set"); the estimate from the fits' turns and how many turns were
    // sampled; the steps added into the pose, and where that pose stands and faces.
    float lensFovDegrees = 0.0f, lensEstimateDegrees = 0.0f;
    const char* lensSource = "";
    uint64_t lensTurns = 0, poseSteps = 0;
    float posePosition[3]{}, poseForward[3]{};
};
Status Snapshot() noexcept;
}
