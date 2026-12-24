// SceneFeed live, DLSS-G seat (seat_dlssg.h): a Streamline the mod starts itself and feeds the way a Streamline game
// feeds it.
//
// Start, in this order, each step named in `why` when it fails: the files (the interposer in the folder; the plug-ins and
// the DLSS-G model in the folder or NVIDIA's driver cache, slota.1, the model also the driver's own, and plug-ins
// nowhere fetched by NVIDIA's updater for the next launch, slota.2), sl.interposer.dll by full path, its
// exports, slInit, the DLSS-G support check for the device's adapter (before Streamline touches the device, and again
// after), slSetD3DDevice, the feature functions, Streamline's device proxy, Reflex low-latency mode. A step that fails
// ends the start for the process. Nothing is unloaded afterwards, on failure or at exit: the mod's own Streamline hooks
// hold addresses inside these modules once they have seen them, and a Streamline that is loaded and never called
// leaves the game as it was.
//
// There is no shutdown on purpose. slShutdown belongs before the device is destroyed, on a thread of the host's; at
// process exit the only place left is a DLL detach, under the loader lock, where Streamline's teardown (threads to
// join, plug-ins to unload) is not safe. The process ends with Streamline loaded, as it does in a game that exits
// without calling it.
//
// A frame, on the presenting thread, with one frame token for its constants, tags and markers:
//   AfterPresent(N-1)  present end of N-1; token N; Reflex sleep; simulation start
//   FirstSubmit        simulation end, render-submit start (at BeforePresent when the frame had no such call)
//   Evaluate           (DLSS Super Resolution / DLAA, when the feed runs it) common constants; depth, motion-vector,
//                      input and output tags; DLSS options; slEvaluateFeature into the feed's list
//   BeforePresent      common constants and tags (unless Evaluate sent them), or no tags; DLSS-G options;
//                      render-submit end, present start
// A latency tool's ping (pclping.1, latency_ping.h) is answered on the frame that picked it up, right after its
// simulation start or before its render-submit end.
// Every marker also goes to the latency monitor (seatlatency.1): the menu's Latency row runs from this simulation start
// to the flip of the first output carrying the frame.
// DLSS-G is asked on once eight frames in a row carried tags and off for every frame without them, before a resize
// or fullscreen change, and when the chain goes. The options are sent every frame, as most Streamline hosts do, so
// the mod's own hooks on slDLSSGSetOptions see a live stream to apply the menu's multiplier to; the seat itself always
// asks for one generated frame.
//
// Which device. Streamline binds to one device per process, and a game often creates devices it throws away before
// the one it renders with. So nothing starts when a device is created: WatchDevice hooks the device class's
// CreateCommandQueue (and CreateCommandQueue1 where the device has it) and loads nothing. The first DIRECT queue the
// game creates on a watched device asks the feed, which may start the seat on that device from inside the hook; the
// queue, and every later DIRECT queue of the game's on that device, is then created through Streamline's device
// proxy and the game is handed the native queue. The hook holds no lock while it asks, and passes straight through
// on a thread that is asking, starting or already inside Streamline's proxy, and for the mod's own queues,
// Streamline's and the driver's.
//
// Reference counts. Streamline's proxies mirror every AddRef and Release onto the object behind them and add one
// reference of their own when made. The device proxy is kept for the process, so the device it was made over lives
// as long. A queue proxy holds the native queue's creation reference: it is kept while anything else still holds the
// queue and let go once only the proxy does.
#include "../../feed_host.hpp"
#include "scene_feed/seat_dlssg.h"
#include "scene_feed/driver_cache_policy.h"
#include "scene_feed/latency_ping.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/model_copies.h"
#include "scene_feed/model_override_policy.h"
#include "ampere_provider_arch.h"
#include "dlssg_preset.h"
#include "dlssg_provider_policy.h"
#include "latency_probe.h"
#include "latency_probe_ring.h"
#include "scene_feed/camera_matrix.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "present_counter.h"
#include "single_module.h"
#include "ui_host.h"
#include "xess/standalone_policy.h"
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <MinHook.h>
#include <type_traits>
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace scene_feed::seat_dlssg
{
namespace
{
constexpr const wchar_t* kFolderName = L"MFGUnlock-Streamline";
// The interposer first: it is the one loaded by path, and the one file the mod ships (slota.1). The rest are found by
// Streamline in the same folder, or, with [SceneFeed] DriverFiles on (the default), in NVIDIA's driver cache
// (driver_cache_policy.h): a player's folder then needs only the interposer.
constexpr const wchar_t* kFiles[] = {
    L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll",
};
constexpr const char* kMissing[] = {
    "missing_sl.interposer.dll", "missing_sl.common.dll", "missing_sl.dlss_g.dll", "missing_sl.reflex.dll",
    "missing_sl.pcl.dll", "missing_nvngx_dlssg.dll",
};
// DLSS Super Resolution / DLAA is optional: with these two in the folder as well, the same Streamline carries it.
constexpr const wchar_t* kDlssFiles[] = { L"sl.dlss.dll", L"nvngx_dlss.dll" };
constexpr const char* kDlssMissing[] = { "missing_sl.dlss.dll", "missing_nvngx_dlss.dll" };

// Who the seat says it is. No application id: Streamline then takes the engine type, the engine version and the
// project id to NGX (its project-id route), which needs no registration with NVIDIA. The project id is the mod's
// own and never changes, so the driver sees one unknown application whatever the game.
constexpr const char* kProjectId = "3c5b0a51-6f2e-4b8d-9d17-4f0b6e2a8c19";   // MFG Unlock: forcefg::kHostProjectId
constexpr const char* kEngineVersion = "1.8.0";

// The synthetic camera's planes and vertical field of view: the values xemfg_standalone::Projection uses for a source
// without a camera, which is what it is asked for below.
constexpr float kCameraNear = camera_matrix::kNear;
constexpr float kCameraFar = camera_matrix::kFar;
constexpr float kCameraFov = camera_matrix::kVerticalFov;

constexpr uint32_t kFramesBeforeOn = 8;        // tagged frames in a row before DLSS-G is asked on
constexpr uint64_t kStatePollMs = 1000;        // Streamline's present errors, looked at about once a second
constexpr uint64_t kSlLogWindowMs = 10000;     // Streamline's warnings and errors: this many lines per window
constexpr uint32_t kSlLogLinesPerWindow = 24;
constexpr size_t kMaxQueues = 32;              // queues remembered with their proxies
constexpr size_t kMaxClasses = 4;              // device classes (function bodies) hooked
constexpr size_t kMaxWatched = 16;             // devices waiting for their first DIRECT queue
// Table slots, counted in d3d12.h. ID3D12Device::CreateCommandQueue follows IUnknown (0-2), ID3D12Object (3-6) and
// GetNodeCount (7). ID3D12Device9::CreateCommandQueue1 is the last of that interface's 76 entries, and is only read
// from a table the device handed out for ID3D12Device9.
constexpr int kCreateCommandQueueSlot = 8;
constexpr int kCreateCommandQueue1Slot = 75;

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[900]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE dlssg ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

const char* ResultName(sl::Result result) noexcept
{
#define SEAT_RESULT(name) case sl::Result::name: return #name;
    switch (result) {
    SEAT_RESULT(eOk) SEAT_RESULT(eErrorIO) SEAT_RESULT(eErrorDriverOutOfDate) SEAT_RESULT(eErrorOSOutOfDate)
    SEAT_RESULT(eErrorOSDisabledHWS) SEAT_RESULT(eErrorDeviceNotCreated) SEAT_RESULT(eErrorNoSupportedAdapterFound)
    SEAT_RESULT(eErrorAdapterNotSupported) SEAT_RESULT(eErrorNoPlugins) SEAT_RESULT(eErrorVulkanAPI)
    SEAT_RESULT(eErrorDXGIAPI) SEAT_RESULT(eErrorD3DAPI) SEAT_RESULT(eErrorNRDAPI) SEAT_RESULT(eErrorNVAPI)
    SEAT_RESULT(eErrorReflexAPI) SEAT_RESULT(eErrorNGXFailed) SEAT_RESULT(eErrorJSONParsing)
    SEAT_RESULT(eErrorMissingProxy) SEAT_RESULT(eErrorMissingResourceState) SEAT_RESULT(eErrorInvalidIntegration)
    SEAT_RESULT(eErrorMissingInputParameter) SEAT_RESULT(eErrorNotInitialized) SEAT_RESULT(eErrorComputeFailed)
    SEAT_RESULT(eErrorInitNotCalled) SEAT_RESULT(eErrorExceptionHandler) SEAT_RESULT(eErrorInvalidParameter)
    SEAT_RESULT(eErrorMissingConstants) SEAT_RESULT(eErrorDuplicatedConstants) SEAT_RESULT(eErrorMissingOrInvalidAPI)
    SEAT_RESULT(eErrorCommonConstantsMissing) SEAT_RESULT(eErrorUnsupportedInterface) SEAT_RESULT(eErrorFeatureMissing)
    SEAT_RESULT(eErrorFeatureNotSupported) SEAT_RESULT(eErrorFeatureMissingHooks) SEAT_RESULT(eErrorFeatureFailedToLoad)
    SEAT_RESULT(eErrorFeatureWrongPriority) SEAT_RESULT(eErrorFeatureMissingDependency)
    SEAT_RESULT(eErrorFeatureManagerInvalidState) SEAT_RESULT(eErrorInvalidState) SEAT_RESULT(eWarnOutOfVRAM)
    }
#undef SEAT_RESULT
    return "unknown";
}

// ---------------------------------------------------------------- the folder
struct Paths
{
    wchar_t folder[1024]{};        // full path without a trailing separator; empty when none could be formed
    wchar_t windows[MAX_PATH]{};   // the Windows directory, for the queue hook's caller test
    HMODULE self = nullptr;        // the mod's own DLL
};

bool FileExists(const wchar_t* path) noexcept
{
    const DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirectoryExists(const wchar_t* path) noexcept
{
    const DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring FullPath(const std::wstring& path)
{
    wchar_t full[1024]{};
    const DWORD length = GetFullPathNameW(path.c_str(), DWORD(std::size(full)), full, nullptr);
    std::wstring out = length && length < std::size(full) ? std::wstring(full, length) : path;
    while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) out.pop_back();
    return out;
}

// The folder a module's file is in, with its trailing separator; empty when unknown. Null: the game's executable.
std::wstring ModuleFolder(HMODULE library)
{
    wchar_t path[1024]{};
    const DWORD length = GetModuleFileNameW(library, path, DWORD(std::size(path)));
    if (!length || length >= std::size(path)) return {};
    std::wstring folder(path, length);
    const size_t end = folder.find_last_of(L"\\/");
    if (end == std::wstring::npos) return {};
    folder.resize(end + 1);
    return folder;
}

void ResolvePaths(Paths& paths) noexcept
{
    try {
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ResolvePaths), &paths.self);
        const UINT windows = GetSystemWindowsDirectoryW(paths.windows, UINT(std::size(paths.windows)));
        if (!windows || windows >= std::size(paths.windows)) paths.windows[0] = 0;

        const std::wstring gameFolder = ModuleFolder(nullptr);
        std::wstring chosen;
        wchar_t asked[1024]{};
        const std::wstring settings = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
        if (!settings.empty())
            GetPrivateProfileStringW(L"SceneFeed", L"StreamlinePath", L"", asked, DWORD(std::size(asked)), settings.c_str());
        if (asked[0]) {
            // The player's choice stands even when the folder is not there: Available says so. A relative path is
            // relative to the game's folder, where the settings file is.
            const std::wstring text = asked;
            const bool absolute = (text.size() > 1 && text[1] == L':') || text.rfind(L"\\\\", 0) == 0;
            chosen = FullPath(absolute ? text : gameFolder + text);
        } else if (mfgunlock::scenefeed::callbacks().streamline_folder
            && !(chosen = mfgunlock::scenefeed::callbacks().streamline_folder()).empty()) {
            // MFG Unlock: the folder the rest of the mod uses (sllocation).
            chosen = FullPath(chosen);
        } else {
            // Beside the mod's DLL, else beside the game's executable: the first that holds the interposer, else the
            // first that exists, else the first.
            std::wstring candidates[2];
            const std::wstring modFolder = paths.self ? ModuleFolder(paths.self) : std::wstring();
            if (!modFolder.empty()) candidates[0] = FullPath(modFolder + kFolderName);
            if (!gameFolder.empty()) candidates[1] = FullPath(gameFolder + kFolderName);
            for (const std::wstring& candidate : candidates)
                if (chosen.empty() && !candidate.empty() && FileExists((candidate + L"\\" + kFiles[0]).c_str())) chosen = candidate;
            for (const std::wstring& candidate : candidates)
                if (chosen.empty() && !candidate.empty() && DirectoryExists(candidate.c_str())) chosen = candidate;
            for (const std::wstring& candidate : candidates)
                if (chosen.empty() && !candidate.empty()) chosen = candidate;
        }
        if (!chosen.empty() && chosen.size() < std::size(paths.folder)) wmemcpy(paths.folder, chosen.c_str(), chosen.size() + 1);
    } catch (...) {
        paths.folder[0] = 0;
    }
}

const Paths& ThePaths() noexcept
{
    static const Paths paths = []() noexcept {
        Paths made;
        ResolvePaths(made);
        return made;
    }();
    return paths;
}

// Whether `path` (of `length` characters) is inside `folder`.
bool Under(const wchar_t* path, size_t length, const wchar_t* folder) noexcept
{
    const size_t folderLength = wcslen(folder);
    return folderLength && length > folderLength && _wcsnicmp(path, folder, folderLength) == 0 && path[folderLength] == L'\\';
}

bool InFolder(HMODULE library) noexcept
{
    wchar_t path[1024]{};
    const DWORD length = GetModuleFileNameW(library, path, DWORD(std::size(path)));
    return length && length < std::size(path) && live_policy::DirectlyIn(path, ThePaths().folder);
}

// ---------------------------------------------------------------- state
struct Api
{
    PFun_slInit* init = nullptr;
    PFun_slIsFeatureSupported* isFeatureSupported = nullptr;
    PFun_slGetFeatureRequirements* getFeatureRequirements = nullptr;   // optional: only logged
    PFun_slGetFeatureVersion* getFeatureVersion = nullptr;             // optional: only logged
    PFun_slGetFeatureFunction* getFeatureFunction = nullptr;
    PFun_slSetD3DDevice* setD3DDevice = nullptr;
    PFun_slUpgradeInterface* upgradeInterface = nullptr;
    PFun_slGetNativeInterface* getNativeInterface = nullptr;
    PFun_slGetNewFrameToken* getNewFrameToken = nullptr;
    PFun_slSetConstants* setConstants = nullptr;
    PFun_slSetTagForFrame* setTagForFrame = nullptr;
    PFun_slDLSSGSetOptions* dlssgSetOptions = nullptr;
    PFun_slDLSSGGetState* dlssgGetState = nullptr;
    PFun_slReflexSetOptions* reflexSetOptions = nullptr;
    PFun_slReflexSleep* reflexSleep = nullptr;
    PFun_slPCLSetMarker* pclSetMarker = nullptr;
    // DLSS Super Resolution: all null when the feature is not there.
    PFun_slEvaluateFeature* evaluateFeature = nullptr;
    PFun_slFreeResources* freeResources = nullptr;                     // optional
    PFun_slDLSSSetOptions* dlssSetOptions = nullptr;
    PFun_slDLSSGetOptimalSettings* dlssGetOptimalSettings = nullptr;   // optional: verified dynamic bounds
};

enum : int { kIdle = 0, kStarted = 1, kFailed = 2 };

std::mutex gStartMutex;
thread_local bool tStarting = false;
std::atomic<int> gState{kIdle};
std::atomic<const char*> gWhy{""};
char gWhyText[72]{};                       // written once, before gWhy points at it
// Written during Start, read once gState says started (and by the queue hook, which is placed last).
Api gApi;
std::atomic<HMODULE> gInterposer{nullptr};
// Written once before kStarted is published. The driver can load the model before the game's first swap chain.
HMODULE gModelAtStart = nullptr;
ID3D12Device* gDevice = nullptr;           // native; Streamline's device for the process
ID3D12Device* gProxyDevice = nullptr;      // Streamline's proxy over it, kept for the process
ID3D12Device9* gProxyDevice9 = nullptr;    // the same proxy, when the device has CreateCommandQueue1
std::atomic<bool> gSupported{false};
std::atomic<bool> gRouteQueues{false};     // the device is the game's: its DIRECT queues go through the proxy
std::atomic<FirstQueue> gAsk{nullptr};     // WatchDevice's callback

// For Snapshot, which takes no lock.
std::atomic<bool> gOn{false};
std::atomic<uint32_t> gStatusBits{0};
std::atomic<uint32_t> gPresented{0};
std::atomic<uint32_t> gMaxGenerated{0};
std::atomic<uint64_t> gTagged{0};
// The frame still owes its simulation-end and render-submit-start markers (FirstSubmit's test, without the lock).
std::atomic<bool> gSubmitPending{true};
latency_ping::Tracker gPing;               // pclping.1: the frame that answers a latency tool's ping
// pclping.1: Streamline's ping message reached the game's window (overlay_platform.h WatchMessage), on its thread. No
// lock: the presenting thread holds the frame's through Reflex's sleep.
void PingSeen() noexcept { gPing.Seen(GetCurrentThreadId()); }
std::atomic<int32_t> gApiError{0};         // from Streamline's present thread
// DLSS Super Resolution. gDlssWhy is a literal or gDlssWhyText, which is written once before it is pointed at.
std::atomic<bool> gDlssReady{false};
std::atomic<const char*> gDlssWhy{"not_started"};
char gDlssWhyText[48]{};
std::atomic<uint64_t> gDlssEvaluated{0};
std::atomic<uint32_t> gDlssFailures{0};
std::atomic<uint64_t> gDlssOutOfVram{0};   // evaluations Streamline answered eWarnOutOfVRAM (done all the same)
// The camera each frame's constants carried (SetConstants): the composer's fitted motion, standing still (no fit),
// or standing still because the fit had no inverse; and the fitted frames' ages added up.
std::atomic<uint64_t> gCameraFitted{0}, gCameraStill{0}, gCameraRefused{0}, gCameraAges{0};
// The rest of the generator's camera (camfov.1). Under Frame::mutex (SetConstants): the field of view estimated from
// the fits' turns, the last fit sampled for it (a fit that came back once is sampled once, however many frames carry
// it), and the pose added up from the fits' steps. The atomics are what Snapshot reports.
live_policy::LensEstimate gLens;
float gLensLast[11]{};
bool gLensLastSet = false;
live_policy::Pose gPose;
std::atomic<float> gLensFovDegrees{0.0f}, gLensEstimateDegrees{0.0f};
std::atomic<const char*> gLensSource{"-"};
std::atomic<uint64_t> gLensTurns{0}, gPoseSteps{0};
std::atomic<float> gPosePosition[3]{}, gPoseForward[3]{};
// A step longer than this many near planes in one frame, or a turn of more than kPoseMaxTurn radians, is a fit gone
// wrong and is left out of the pose (the frame keeps the pose it had).
constexpr double kPoseMaxMove = 10.0;
constexpr double kPoseMaxTurn = 0.5;

struct Frame
{
    std::recursive_mutex mutex;
    IDXGISwapChain* chain = nullptr;       // identity only: the menu's proxy owns it
    uint32_t width = 0, height = 0;        // the chain's
    sl::FrameToken* token = nullptr;       // the frame being rendered; Streamline's object
    uint32_t index = 0;                    // the one frame id, behind the token
    bool submitMarked = false;             // simulation end and render-submit start went out for the token
    bool constantsSet = false;             // common constants went out for the token (once per frame)
    bool presentOpen = false;              // present start went out, present end has not
    bool tagsSet = false;                  // the last frame carried tags
    bool tagged = false;                   // depth and vectors are tagged for the token already (Evaluate did it)
    bool inverted = false;                 // the depth convention last fed
    float jitterX = 0.0f, jitterY = 0.0f;  // the frame's sub-pixel jitter, in pixels of the depth and vectors
    bool reset = false;                    // the frame starts temporal history again
    // The camera's motion since the frame before (live::FeedFrame::camera), and whether the generator reads the copies
    // turned the presented image's way up (FeedFrame::screenDepth): the matrix is turned with them.
    bool cameraKnown = false, cameraScreen = false;
    float camera[11]{};
    uint32_t cameraAge = 0;
    // The rest of the camera (live::FeedFrame::generatorFov, generatorPose; camfov.1).
    float generatorFov = -1.0f;
    bool generatorFovGame = false;         // that field of view is the game's own (floor.1)
    bool generatorPose = true;
    bool on = false;                       // DLSS-G asked on
    // DLSS Super Resolution options last sent (dlssMode UINT32_MAX: none, or off).
    uint32_t dlssMode = UINT32_MAX, dlssOutputWidth = 0, dlssOutputHeight = 0;
    bool dlssHdr = false;
    uint32_t taggedRun = 0;                // tagged frames in a row
    uint32_t transitions = 0;
    uint64_t polledMs = 0;
    uint32_t statusLogged = UINT32_MAX;
    int32_t apiErrorLogged = 0;
    HRESULT presentError = S_OK;
};
Frame gFrame;

sl::ViewportHandle Viewport() noexcept { return sl::ViewportHandle(uint32_t(0)); }

// A failed call: counted, and logged when it differs from the last one logged (a bounded number of lines).
void Note(const char* call, sl::Result result) noexcept
{
    if (result == sl::Result::eOk) return;
    static std::atomic<uint64_t> last{0};
    static std::atomic<uint32_t> lines{0};
    const uint64_t key = (uint64_t(reinterpret_cast<uintptr_t>(call)) << 16) ^ uint64_t(uint32_t(result));
    if (last.exchange(key, std::memory_order_relaxed) == key) return;
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 48) return;
    Log(L"%hs returned %hs (0x%X)", call, ResultName(result), unsigned(result));
}

// ---------------------------------------------------------------- Streamline's callbacks
// Any Streamline thread. Warnings and errors only, a bounded number per window.
void OnStreamlineLog(sl::LogType type, const char* message)
{
    if ((type != sl::LogType::eWarn && type != sl::LogType::eError) || !message || !*message) return;
    static std::atomic<uint64_t> windowStart{0};
    static std::atomic<uint32_t> windowLines{0};
    static std::atomic<uint32_t> dropped{0};
    const uint64_t now = GetTickCount64();
    uint64_t start = windowStart.load(std::memory_order_relaxed);
    if (now - start >= kSlLogWindowMs && windowStart.compare_exchange_strong(start, now)) windowLines.store(0, std::memory_order_relaxed);
    if (windowLines.fetch_add(1, std::memory_order_relaxed) >= kSlLogLinesPerWindow) {
        dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    wchar_t text[640]{};
    int length = MultiByteToWideChar(CP_UTF8, 0, message, int(strnlen(message, 600)), text, int(std::size(text)) - 1);
    if (length <= 0) return;
    while (length > 0 && (text[length - 1] == L'\n' || text[length - 1] == L'\r' || text[length - 1] == L' ')) text[--length] = 0;
    if (!length) return;
    const wchar_t* const kind = type == sl::LogType::eError ? L"error" : L"warning";
    const uint32_t missed = dropped.exchange(0, std::memory_order_relaxed);
    wchar_t line[800]{};
    if (missed) swprintf_s(line, L"SCENEFEED_LIVE sl %ls: %ls (%u more not shown)", kind, text, missed);
    else swprintf_s(line, L"SCENEFEED_LIVE sl %ls: %ls", kind, text);
    single_module::Log(line);
}

// Streamline's present thread, when DXGI returned an error there: it may only store it.
void OnApiError(const sl::APIError& error)
{
    gApiError.store(static_cast<int32_t>(error.hres), std::memory_order_relaxed);
}

// ---------------------------------------------------------------- queues
struct QueueEntry
{
    ID3D12CommandQueue* native = nullptr;   // identity; kept alive by the proxy
    ID3D12CommandQueue* proxy = nullptr;    // one reference
};
SRWLOCK gQueueLock = SRWLOCK_INIT;
QueueEntry gQueues[kMaxQueues];
thread_local bool tCreating = false;        // this thread is inside Streamline's proxy, which calls the hooked function
thread_local bool tAsking = false;          // this thread is inside WatchDevice's callback, which may start the seat
std::atomic<uint32_t> gQueuesLogged{0};

using CreateQueueFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using CreateQueue1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device9*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, REFIID, void**);

// One function body with a detour on it. `original` is MinHook's trampoline, written before the hook is enabled;
// an entry is never taken back once its hook runs.
struct HookedBody
{
    void* target = nullptr;
    void* original = nullptr;
};
std::mutex gHookMutex;
HookedBody gQueueHooks[kMaxClasses];        // ID3D12Device::CreateCommandQueue, one per device class
HookedBody gQueue1Hooks[kMaxClasses];       // ID3D12Device9::CreateCommandQueue1

// Devices WatchDevice was given that have not created a DIRECT queue yet. Identities only, never dereferenced.
SRWLOCK gWatchLock = SRWLOCK_INIT;
ID3D12Device* gWatched[kMaxWatched]{};
size_t gWatchNext = 0;

void Watch(ID3D12Device* device) noexcept
{
    AcquireSRWLockExclusive(&gWatchLock);
    bool known = false;
    for (ID3D12Device* watched : gWatched) known = known || watched == device;
    if (!known) gWatched[gWatchNext++ % kMaxWatched] = device;   // the oldest gives way
    ReleaseSRWLockExclusive(&gWatchLock);
}

bool Watched(ID3D12Device* device) noexcept
{
    bool known = false;
    AcquireSRWLockShared(&gWatchLock);
    for (ID3D12Device* watched : gWatched) known = known || watched == device;
    ReleaseSRWLockShared(&gWatchLock);
    return known;
}

void Unwatch(ID3D12Device* device) noexcept
{
    AcquireSRWLockExclusive(&gWatchLock);
    for (ID3D12Device*& watched : gWatched)
        if (watched == device) watched = nullptr;
    ReleaseSRWLockExclusive(&gWatchLock);
}

// Keeps `proxy` (its reference moves here) for `native`. Entries whose queue only the proxy still holds are let go
// first: the game released the queue, and the proxy's reference is the one that ends it. False: no room, the
// reference stays the caller's.
bool Remember(ID3D12CommandQueue* native, ID3D12CommandQueue* proxy) noexcept
{
    ID3D12CommandQueue* retired[kMaxQueues]{};
    size_t retiredCount = 0;
    bool kept = false;
    AcquireSRWLockExclusive(&gQueueLock);
    for (QueueEntry& entry : gQueues) {
        if (!entry.native) continue;
        entry.native->AddRef();
        if (entry.native->Release() == 1) {
            retired[retiredCount++] = entry.proxy;
            entry = {};
        }
    }
    for (QueueEntry& entry : gQueues) {
        if (entry.native) continue;
        entry.native = native;
        entry.proxy = proxy;
        kept = true;
        break;
    }
    ReleaseSRWLockExclusive(&gQueueLock);
    for (size_t index = 0; index < retiredCount; ++index) retired[index]->Release();
    return kept;
}

ID3D12CommandQueue* ProxyOf(ID3D12CommandQueue* native) noexcept
{
    ID3D12CommandQueue* proxy = nullptr;
    AcquireSRWLockShared(&gQueueLock);
    for (const QueueEntry& entry : gQueues) {
        if (entry.native != native) continue;
        proxy = entry.proxy;
        break;
    }
    ReleaseSRWLockShared(&gQueueLock);
    return proxy;
}

void Forget(ID3D12CommandQueue* native) noexcept
{
    ID3D12CommandQueue* proxy = nullptr;
    AcquireSRWLockExclusive(&gQueueLock);
    for (QueueEntry& entry : gQueues) {
        if (entry.native != native) continue;
        proxy = entry.proxy;
        entry = {};
        break;
    }
    ReleaseSRWLockExclusive(&gQueueLock);
    if (proxy) proxy->Release();
}

// A queue made by Streamline's device proxy, which runs the plug-ins' queue hooks and wraps it. `native` receives
// the queue behind the wrapper (one reference); the wrapper is remembered for the chain's creation. `creator`: the
// caller used CreateCommandQueue1, and the proxy's own revision of that call keeps its creator id.
HRESULT CreateThroughProxy(const D3D12_COMMAND_QUEUE_DESC& desc, const IID* creator, ID3D12CommandQueue** native) noexcept
{
    *native = nullptr;
    if (!gProxyDevice || !gApi.getNativeInterface || (creator && !gProxyDevice9)) return E_NOINTERFACE;
    ID3D12CommandQueue* proxy = nullptr;
    HRESULT hr = E_FAIL;
    {
        const bool outer = tCreating;
        tCreating = true;
        // Always as ID3D12CommandQueue: the proxy hands back the native queue for interfaces it does not wrap.
        hr = creator
            ? gProxyDevice9->CreateCommandQueue1(&desc, *creator, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&proxy))
            : gProxyDevice->CreateCommandQueue(&desc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&proxy));
        tCreating = outer;
    }
    if (FAILED(hr) || !proxy) return FAILED(hr) ? hr : E_FAIL;
    void* base = nullptr;
    const sl::Result result = gApi.getNativeInterface(proxy, &base);
    if (result != sl::Result::eOk || !base) {
        Note("slGetNativeInterface", result);
        proxy->Release();
        return E_FAIL;
    }
    ID3D12CommandQueue* const queue = static_cast<ID3D12CommandQueue*>(base);
    // No wrapper was made (the same object came back), or there is no room to keep it: the queue is used as it is,
    // which Streamline accepts at swap chain creation.
    if (queue == proxy || !Remember(queue, proxy)) proxy->Release();
    else if (gQueuesLogged.fetch_add(1, std::memory_order_relaxed) < 8)
        Log(L"queue %p (type %d) created through Streamline's device proxy", static_cast<void*>(queue), int(desc.Type));
    *native = queue;
    return hr;
}

// Whether a CreateCommandQueue call on the seat's device is the game's. The mod's own queues, Streamline's and its
// plug-ins', and those of the driver and system components stay as they are.
bool GameCaller(void* returnAddress) noexcept
{
    HMODULE owner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(returnAddress), &owner) || !owner)
        return true;   // code outside any image is the game's (packed or generated)
    const Paths& paths = ThePaths();
    if (owner == paths.self) return false;
    wchar_t path[1024]{};
    const DWORD length = GetModuleFileNameW(owner, path, DWORD(std::size(path)));
    if (!length || length >= std::size(path)) return true;
    return !Under(path, length, paths.folder) && !Under(path, length, paths.windows);
}

// A queue creation that reached a hooked body. True: the seat created the queue through Streamline's proxy and
// `native` is it (one reference). False: the caller creates it as it would have been.
//
// A DIRECT queue the game creates on a watched device is where the feed is asked, once per device, whether the seat
// starts on it: no lock is held, and Start may run on this thread from inside the callback. While this thread is
// asking, starting, or inside Streamline's proxy, every creation passes through (Streamline and its plug-ins create
// queues of their own on the device, and the proxy calls the hooked body).
bool SeatQueue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* desc, const IID* creator, void** out, void* caller,
    ID3D12CommandQueue** native) noexcept
{
    if (tCreating || tStarting || tAsking || !desc || !out || desc->Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    const int state = gState.load(std::memory_order_acquire);
    const bool mayAsk = state == kIdle && Watched(self);
    const bool mayRoute = state == kStarted && self == gDevice;
    if ((!mayAsk && !mayRoute) || !GameCaller(caller)) return false;
    if (mayAsk) {
        Unwatch(self);
        if (const FirstQueue ask = gAsk.load(std::memory_order_acquire)) {
            tAsking = true;
            ask(self);
            tAsking = false;
        }
    }
    if (!Started() || self != gDevice || !gRouteQueues.load(std::memory_order_acquire)) return false;
    return SUCCEEDED(CreateThroughProxy(*desc, creator, native)) && *native;
}

// MFG Unlock (seat_dlssg.h, PresentQueues).
thread_local PresentQueues* tPresentQueues = nullptr;

// The game gets the native queue, as the interface it asked for. False (it asked for something a queue is not):
// the seat's queue is given up and the creation goes the ordinary way.
bool HandOver(ID3D12CommandQueue* native, REFIID riid, void** out) noexcept
{
    const HRESULT asked = native->QueryInterface(riid, out);
    if (FAILED(asked)) Forget(native);
    native->Release();
    return SUCCEEDED(asked);
}

// One detour instance per hooked class, so each returns through its own trampoline.
template <int Index>
HRESULT STDMETHODCALLTYPE HookCreateQueue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** out)
{
    ID3D12CommandQueue* native = nullptr;
    if (out && PresentQueues::Create(self, desc, &native) && HandOver(native, riid, out)) return S_OK;
    native = nullptr;
    if (SeatQueue(self, desc, nullptr, out, _ReturnAddress(), &native) && HandOver(native, riid, out)) return S_OK;
    return reinterpret_cast<CreateQueueFn>(gQueueHooks[Index].original)(self, desc, riid, out);
}

template <int Index>
HRESULT STDMETHODCALLTYPE HookCreateQueue1(ID3D12Device9* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID creator, REFIID riid,
    void** out)
{
    ID3D12CommandQueue* native = nullptr;
    if (out && PresentQueues::Create(self, desc, &native) && HandOver(native, riid, out)) return S_OK;
    native = nullptr;
    if (SeatQueue(self, desc, &creator, out, _ReturnAddress(), &native) && HandOver(native, riid, out)) return S_OK;
    return reinterpret_cast<CreateQueue1Fn>(gQueue1Hooks[Index].original)(self, desc, creator, riid, out);
}

static_assert(kMaxClasses == 4, "one detour instance per class slot below");

void* QueueDetour(size_t index) noexcept
{
    switch (index) {
    case 0: return reinterpret_cast<void*>(&HookCreateQueue<0>);
    case 1: return reinterpret_cast<void*>(&HookCreateQueue<1>);
    case 2: return reinterpret_cast<void*>(&HookCreateQueue<2>);
    default: return reinterpret_cast<void*>(&HookCreateQueue<3>);
    }
}

void* Queue1Detour(size_t index) noexcept
{
    switch (index) {
    case 0: return reinterpret_cast<void*>(&HookCreateQueue1<0>);
    case 1: return reinterpret_cast<void*>(&HookCreateQueue1<1>);
    case 2: return reinterpret_cast<void*>(&HookCreateQueue1<2>);
    default: return reinterpret_cast<void*>(&HookCreateQueue1<3>);
    }
}

// Code in a loaded image, pinned for the process before it is hooked.
bool Pinned(void* target) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    HMODULE owner = nullptr;
    return target && VirtualQuery(target, &memory, sizeof(memory)) == sizeof(memory) && memory.Type == MEM_IMAGE && memory.AllocationBase
        && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, static_cast<LPCWSTR>(target), &owner)
        && owner == static_cast<HMODULE>(memory.AllocationBase);
}

// A detour on one function body, once: a body already in `table` is left as it is. Under gHookMutex.
bool PlaceHook(HookedBody* table, void* target, void* (*detour)(size_t) noexcept, const wchar_t* name) noexcept
{
    for (size_t index = 0; index < kMaxClasses; ++index)
        if (table[index].target == target) return true;
    for (size_t index = 0; index < kMaxClasses; ++index) {
        HookedBody& entry = table[index];
        if (entry.target) continue;
        if (!Pinned(target)) {
            Log(L"%ls is not hooked: %p is not code in a loaded image", name, target);
            return false;
        }
        MH_STATUS status = MH_CreateHook(target, detour(index), &entry.original);
        if (status == MH_OK && entry.original) {
            entry.target = target;
            status = MH_EnableHook(target);
            if (status != MH_OK) {
                MH_RemoveHook(target);
                entry = {};
            }
        } else if (status == MH_OK) {
            MH_RemoveHook(target);
            status = MH_ERROR_MEMORY_ALLOC;
        }
        Log(L"%ls at %p %ls (MinHook status %d)", name, target, status == MH_OK ? L"hooked" : L"NOT hooked", int(status));
        return status == MH_OK;
    }
    Log(L"%ls at %p is not hooked: no room for another device class", name, target);
    return false;
}

// The function bodies behind the device's tables, which every device of its class and every interface revision
// reaches. Idempotent. True: CreateCommandQueue of this device's class is hooked. May throw (the lock).
bool EnsureQueueHooks(ID3D12Device* device)
{
    std::lock_guard lock(gHookMutex);
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) return false;
    void* const target = (*reinterpret_cast<void***>(device))[kCreateCommandQueueSlot];
    const bool placed = PlaceHook(gQueueHooks, target, &QueueDetour, L"ID3D12Device::CreateCommandQueue");
    // CreateCommandQueue1 came with ID3D12Device9. Its slot is read from the table the device hands out for that
    // interface, so a runtime without it is never read past the end of a shorter table.
    ID3D12Device9* device9 = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device9))) && device9) {
        void* const target1 = (*reinterpret_cast<void***>(device9))[kCreateCommandQueue1Slot];
        device9->Release();
        if (target1 && target1 != target) PlaceHook(gQueue1Hooks, target1, &Queue1Detour, L"ID3D12Device9::CreateCommandQueue1");
    }
    return placed;
}

// The seat's device is the game's own: its DIRECT queues go through Streamline's proxy from here on.
bool RouteGameQueues(ID3D12Device* device) noexcept
{
    gRouteQueues.store(true, std::memory_order_release);
    try {
        return EnsureQueueHooks(device);
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------- start
bool Fail(const char* format, ...) noexcept
{
    va_list arguments;
    va_start(arguments, format);
    _vsnprintf_s(gWhyText, std::size(gWhyText), _TRUNCATE, format, arguments);
    va_end(arguments);
    gWhy.store(gWhyText, std::memory_order_release);
    return false;
}

template <typename Function>
bool Export(HMODULE library, const char* name, Function*& out) noexcept
{
    out = reinterpret_cast<Function*>(GetProcAddress(library, name));
    return out != nullptr;
}

template <typename Function>
bool FeatureFunction(sl::Feature feature, const char* name, Function*& out, sl::Result& result) noexcept
{
    void* raw = nullptr;
    result = gApi.getFeatureFunction(feature, name, raw);
    out = result == sl::Result::eOk ? reinterpret_cast<Function*>(raw) : nullptr;
    return out != nullptr;
}

bool FileVersion(const wchar_t* path, unsigned version[4]) noexcept
{
    try {
        DWORD ignored = 0;
        const DWORD bytes = GetFileVersionInfoSizeW(path, &ignored);
        if (!bytes) return false;
        std::vector<uint8_t> data(bytes);
        if (!GetFileVersionInfoW(path, 0, bytes, data.data())) return false;
        VS_FIXEDFILEINFO* fixed = nullptr;
        UINT fixedBytes = 0;
        if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&fixed), &fixedBytes) || !fixed
            || fixedBytes < sizeof(*fixed) || fixed->dwSignature != 0xFEEF04BDu)
            return false;
        version[0] = HIWORD(fixed->dwFileVersionMS);
        version[1] = LOWORD(fixed->dwFileVersionMS);
        version[2] = HIWORD(fixed->dwFileVersionLS);
        version[3] = LOWORD(fixed->dwFileVersionLS);
        return true;
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------- NVIDIA's driver cache (slota.1)
// [SceneFeed] DriverFiles: on unless set to 0. Read once: the plug-in set is chosen once per process.
bool DriverFilesWanted() noexcept
{
    static const bool wanted = [] {
        try {
            const std::wstring settings = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
            return settings.empty() || GetPrivateProfileIntW(L"SceneFeed", L"DriverFiles", 1, settings.c_str()) != 0;
        } catch (...) { return true; }
    }();
    return wanted;
}

// [SceneFeed] NgxCacheOff=1, a test switch, off unless set (slota.2): NGX is told to leave its download cache alone
// (__NGX_DISABLE_UPDATER=1 in this process, before slInit), and the seat counts no downloaded model, so DLSS-G runs on
// the driver's own nvngx_dlssg.dll as on a PC that never downloaded one. The plug-ins still come from the cache.
bool NgxCacheOff() noexcept
{
    static const bool off = [] {
        try {
            const std::wstring settings = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
            return !settings.empty() && GetPrivateProfileIntW(L"SceneFeed", L"NgxCacheOff", 0, settings.c_str()) != 0;
        } catch (...) { return false; }
    }();
    return off;
}

// RegGetValueW from advapi32, resolved at run time so the DLL keeps its kernel32/user32/gdi32-only static imports
// (session_diagnostics.cpp Registry::Load does the same). From System32 only, and never loaded under the loader lock:
// there it is used only if the process already has it. Null when it cannot be had.
using RegGetValueFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);
RegGetValueFn RegistryReader() noexcept
{
    HMODULE advapi = GetModuleHandleW(L"advapi32.dll");
    if (!advapi && !single_overlay::native::InsideLoader())
        advapi = LoadLibraryExW(L"advapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return advapi ? reinterpret_cast<RegGetValueFn>(GetProcAddress(advapi, "RegGetValueW")) : nullptr;
}

// The cache root, found the way Streamline finds it (sl.ota getNGXPath): the driver's OTACachePath, else
// %ProgramData%\NVIDIA\NGX\models (Staging\models on a staging CDN). Empty when there is none, and when the registry
// cannot be read: Streamline reads it, so assuming the default could name a different cache from Streamline's.
std::wstring DriverCacheRoot()
{
    const RegGetValueFn regGetValue = RegistryReader();
    if (!regGetValue) return {};
    constexpr const wchar_t* kKey = L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore";
    wchar_t value[MAX_PATH]{};
    DWORD bytes = sizeof(value);
    if (regGetValue(HKEY_LOCAL_MACHINE, kKey, L"OTACachePath", RRF_RT_REG_SZ, nullptr, value, &bytes) == ERROR_SUCCESS
        && value[0])
        return FullPath(value);
    DWORD cdn = 0;
    bytes = sizeof(cdn);
    const bool staging = regGetValue(HKEY_LOCAL_MACHINE, kKey, L"CDNServerType", RRF_RT_REG_DWORD, nullptr, &cdn, &bytes)
        == ERROR_SUCCESS && cdn == 1;
    wchar_t programData[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"ProgramData", programData, DWORD(std::size(programData)));
    if (!length || length >= std::size(programData)) return {};
    return FullPath(std::wstring(programData) + (staging ? L"\\NVIDIA\\NGX\\Staging\\models" : L"\\NVIDIA\\NGX\\models"));
}

// The manifest, nvngx_config.txt, read whole (it is a few kilobytes; anything over 1 MiB is not one).
std::string ReadManifest(const std::wstring& root)
{
    const HANDLE file = CreateFileW((root + L"\\nvngx_config.txt").c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    std::string text;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= (1 << 20)) {
        text.resize(size_t(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, text.data(), DWORD(text.size()), &read, nullptr)) read = 0;
        text.resize(read);
    }
    CloseHandle(file);
    return text;
}

// A download the manifest lists with a non-zero version and whose file is on disk:
// <root>\<section>\versions\<id>\files\<architecture><suffix>. `found` gets the file's full path.
bool CacheHas(const std::wstring& root, std::string_view manifest, const char* section, const char* key,
    const wchar_t* suffix, std::wstring& found)
{
    found.clear();
    const driver_cache::Version version = driver_cache::ManifestVersion(manifest, section, key);
    if (version.Zero()) return false;
    std::wstring folder = root + L"\\";
    for (const char* c = section; *c; ++c) folder += wchar_t(*c);
    folder += L"\\versions\\" + driver_cache::VersionFolder(version) + L"\\files\\";
    WIN32_FIND_DATAW data{};
    const HANDLE find = FindFirstFileExW((folder + L"*" + suffix).c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
        nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return false;
    do {
        if (!(data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
            found = folder + data.cFileName;
            break;
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return !found.empty();
}

struct DriverCache
{
    std::wstring root;
    driver_cache::Offer offer;
    std::wstring dlssgPlugin, dlssgModel, dlssModel;   // for the log
    // The driver's own files (slota.2): its NGX folder in the driver store, its nvngx_dlssg.dll (NGX's fallback
    // model) and nvngx_update.exe, the driver's version from the updater's file version, and the GPU's architecture
    // (NVAPI, one NVIDIA GPU; 0 otherwise).
    std::wstring driverFolder, driverDlssg, updater;
    unsigned driverDlssgVersion[4]{};
    uint32_t driverVersion = 0, architecture = 0;
    driver_cache::Driver driver;
};

// What the cache's manifest lists with its files on disk. `out` (optional) gets the files for the log.
driver_cache::Offer ScanCache(const std::wstring& root, DriverCache* out)
{
    driver_cache::Offer offer;
    if (root.empty()) return offer;
    const std::string manifest = ReadManifest(root);
    if (manifest.empty()) return offer;
    std::wstring found, model;
    bool plugins = true;
    for (const char* section : driver_cache::kPluginSections) {
        const bool has = CacheHas(root, manifest, section, driver_cache::kPluginKey, driver_cache::kPluginSuffix, found);
        if (has && out && !strcmp(section, "sl_dlss_g_0")) out->dlssgPlugin = found;
        plugins = plugins && has;
    }
    offer.plugins = plugins;
    offer.dlssPlugin = CacheHas(root, manifest, driver_cache::kDlssPluginSection, driver_cache::kPluginKey,
        driver_cache::kPluginSuffix, found);
    offer.dlssgModel = CacheHas(root, manifest, driver_cache::kDlssgModelSection, driver_cache::kModelKey,
        driver_cache::kModelSuffix, model);
    if (out) out->dlssgModel = model;
    offer.dlssModel = CacheHas(root, manifest, driver_cache::kDlssModelSection, driver_cache::kModelKey,
        driver_cache::kModelSuffix, model);
    if (out) out->dlssModel = model;
    return offer;
}

// The driver's NGX folder, found the way Streamline finds it (sl.ota getDriverPath): NGXPath under the display
// driver's service (with and without Parameters), else the older FullPath. Only a folder inside the driver store
// counts, since the updater is run from it. Empty when there is none.
std::wstring DriverStorePath(RegGetValueFn regGetValue)
{
    if (!regGetValue) return {};
    struct Key { const wchar_t* key; const wchar_t* value; };
    static constexpr Key kKeys[] = {
        {L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore", L"NGXPath"},
        {L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath"},
        {L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath"},
    };
    wchar_t systemFolder[MAX_PATH]{};
    const UINT systemLength = GetSystemDirectoryW(systemFolder, UINT(std::size(systemFolder)));
    if (!systemLength || systemLength >= std::size(systemFolder)) return {};
    for (const Key& key : kKeys) {
        wchar_t value[MAX_PATH]{};
        DWORD bytes = sizeof(value);
        if (regGetValue(HKEY_LOCAL_MACHINE, key.key, key.value, RRF_RT_REG_SZ, nullptr, value, &bytes) != ERROR_SUCCESS
            || !value[0])
            continue;
        std::wstring path = FullPath(value);
        while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
        if (path.empty() || !DirectoryExists(path.c_str()) || !driver_cache::InDriverStore(path, systemFolder)) continue;
        return path;
    }
    return {};
}

// The driver's own files (slota.2), into `out`.
void ScanDriver(RegGetValueFn regGetValue, DriverCache& out)
{
    out.driverFolder = DriverStorePath(regGetValue);
    if (out.driverFolder.empty()) return;
    const std::wstring dlssg = out.driverFolder + L"\\nvngx_dlssg.dll";
    if (FileExists(dlssg.c_str()) && FileVersion(dlssg.c_str(), out.driverDlssgVersion)) {
        out.driverDlssg = dlssg;
        const unsigned* v = out.driverDlssgVersion;
        out.driver.dlssg = dlssg_provider_policy::IsSupportedVersion({uint16_t(v[0]), uint16_t(v[1]), uint16_t(v[2])});
    }
    const std::wstring updater = out.driverFolder + L"\\nvngx_update.exe";
    unsigned version[4]{};
    if (FileExists(updater.c_str()) && FileVersion(updater.c_str(), version)) {
        out.updater = updater;
        out.driverVersion = driver_cache::DriverVersion(version[2], version[3]);
    }
    // The patch worker detects the GPUs when it starts; should this come first, detect them here (idempotent; never
    // under the loader lock, which TheDriverCache keeps out of).
    if (!ampere_provider_arch::Detected()) ampere_provider_arch::DetectAndArm();
    out.architecture = ampere_provider_arch::Read().singleGpuArchitecture;
    out.driver.updater = !out.updater.empty() && out.driverVersion >= driver_cache::kUpdaterMinimumDriver
        && !driver_cache::UpdaterArguments(out.architecture).empty();
}

// What the cache offers, looked at once per process: Streamline reads it once too, inside slInit.
const DriverCache& TheDriverCache() noexcept
{
    // Never first looked at under the loader lock (the registry may need advapi32 loaded). Until it has been, the
    // cache offers nothing, which keeps the seat waiting rather than wrong.
    static const DriverCache nothing;
    static std::atomic<bool> looked{false};
    if (!looked.load(std::memory_order_acquire) && single_overlay::native::InsideLoader()) return nothing;
    static const DriverCache cache = [] {
        DriverCache out;
        try {
            if (!DriverFilesWanted()) return out;
            const RegGetValueFn regGetValue = RegistryReader();
            ScanDriver(regGetValue, out);
            out.root = DriverCacheRoot();
            out.offer = ScanCache(out.root, &out);
            // The test switch: as if no model had been downloaded.
            if (NgxCacheOff()) out.offer.dlssgModel = out.offer.dlssModel = false;
        } catch (...) {
            out.offer = {};
            out.driver = {};
        }
        return out;
    }();
    looked.store(true, std::memory_order_release);
    return cache;
}

// ---------------------------------------------------------------- NVIDIA's updater (slota.2)
// A PC with the plug-ins nowhere has NVIDIA's updater fetch them, once per process, as Streamline would on its own
// slInit (which the seat cannot reach without them). The updater runs detached and hidden, at below-normal priority,
// from the driver's folder; the seat starts on the next launch. Its end is noticed the next time the seat is asked
// whether it can start, and the cache is read again then to tell a fetch from a failure.
SRWLOCK gDownloadLock = SRWLOCK_INIT;
HANDLE gDownloadProcess = nullptr;
ULONGLONG gDownloadStarted = 0;
bool gDownloadTried = false;
driver_cache::Download gDownload = driver_cache::Download::eNone;

driver_cache::Download DownloadStep() noexcept
{
    using driver_cache::Download;
    if (single_overlay::native::InsideLoader()) {
        AcquireSRWLockShared(&gDownloadLock);
        const Download now = gDownload;
        ReleaseSRWLockShared(&gDownloadLock);
        return now;
    }
    AcquireSRWLockExclusive(&gDownloadLock);
    try {
        const DriverCache& cache = TheDriverCache();
        if (!gDownloadTried) {
            gDownloadTried = true;
            const std::wstring arguments = driver_cache::UpdaterArguments(cache.architecture);
            std::wstring command = L"\"" + cache.updater + L"\" " + arguments;
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESHOWWINDOW;
            startup.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION process{};
            if (!arguments.empty() && CreateProcessW(cache.updater.c_str(), command.data(), nullptr, nullptr, FALSE,
                    CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, cache.driverFolder.c_str(), &startup, &process)) {
                CloseHandle(process.hThread);
                gDownloadProcess = process.hProcess;
                gDownloadStarted = GetTickCount64();
                gDownload = Download::eRunning;
                Log(L"driver files: the Streamline plug-ins are in neither the driver cache nor the folder; NVIDIA's updater "
                    L"fetches them for the next launch (process %lu): %ls", process.dwProcessId, command.c_str());
            } else {
                Log(L"driver files: NVIDIA's updater could not be started (error %lu): %ls", GetLastError(), command.c_str());
            }
        } else if (gDownload == Download::eRunning && gDownloadProcess
            && WaitForSingleObject(gDownloadProcess, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            if (!GetExitCodeProcess(gDownloadProcess, &code)) code = DWORD(-1);
            CloseHandle(gDownloadProcess);
            gDownloadProcess = nullptr;
            const bool fetched = ScanCache(cache.root, nullptr).plugins;
            gDownload = fetched ? Download::eFetched : Download::eFailed;
            Log(L"driver files: NVIDIA's updater finished after %.1f s (exit code 0x%lX); the driver cache %ls the plug-ins%ls",
                double(GetTickCount64() - gDownloadStarted) / 1000.0, code, fetched ? L"now holds" : L"still lacks",
                fetched ? L": they are used from the next launch" : L"");
        }
    } catch (...) {}
    const Download now = gDownload;
    ReleaseSRWLockExclusive(&gDownloadLock);
    return now;
}

// alpha.43: the DLSS Super Resolution model the same way (driver_cache_policy.h ModelUpdaterArguments). It has no
// driver fallback, and NGX never runs its updater for an app that ships no model, so a PC without one has NVIDIA's
// updater fetch it, once per process and never beside the plug-ins' run (one updater at a time); DLSS runs from the
// next launch. The plan asks for it only with a usable updater (a driver from 565 on, in the driver store).
HANDLE gDlssDownloadProcess = nullptr;
ULONGLONG gDlssDownloadStarted = 0;
bool gDlssDownloadTried = false;
driver_cache::Download gDlssDownload = driver_cache::Download::eNone;

driver_cache::Download DlssDownloadStep() noexcept
{
    using driver_cache::Download;
    if (single_overlay::native::InsideLoader()) {
        AcquireSRWLockShared(&gDownloadLock);
        const Download now = gDlssDownload;
        ReleaseSRWLockShared(&gDownloadLock);
        return now;
    }
    // The plug-ins' run first: it is followed (and its end noticed) by DownloadStep, under the same lock.
    AcquireSRWLockShared(&gDownloadLock);
    const bool pluginsTried = gDownloadTried;
    ReleaseSRWLockShared(&gDownloadLock);
    if (pluginsTried) DownloadStep();
    AcquireSRWLockExclusive(&gDownloadLock);
    try {
        const DriverCache& cache = TheDriverCache();
        if (!gDlssDownloadTried && gDownload != Download::eRunning) {
            gDlssDownloadTried = true;
            const std::wstring arguments = driver_cache::ModelUpdaterArguments(driver_cache::kDlssModelSection);
            std::wstring command = L"\"" + cache.updater + L"\" " + arguments;
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESHOWWINDOW;
            startup.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION process{};
            if (!arguments.empty() && !cache.updater.empty() && CreateProcessW(cache.updater.c_str(), command.data(),
                    nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                    cache.driverFolder.c_str(), &startup, &process)) {
                CloseHandle(process.hThread);
                gDlssDownloadProcess = process.hProcess;
                gDlssDownloadStarted = GetTickCount64();
                gDlssDownload = Download::eRunning;
                Log(L"driver files: the DLSS model is in neither the driver cache nor the folder; NVIDIA's updater fetches "
                    L"it for the next launch (process %lu): %ls", process.dwProcessId, command.c_str());
            } else {
                Log(L"driver files: NVIDIA's updater could not be started for the DLSS model (error %lu): %ls",
                    GetLastError(), command.c_str());
            }
        } else if (gDlssDownload == Download::eRunning && gDlssDownloadProcess
            && WaitForSingleObject(gDlssDownloadProcess, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            if (!GetExitCodeProcess(gDlssDownloadProcess, &code)) code = DWORD(-1);
            CloseHandle(gDlssDownloadProcess);
            gDlssDownloadProcess = nullptr;
            const bool fetched = ScanCache(cache.root, nullptr).dlssModel;
            gDlssDownload = fetched ? Download::eFetched : Download::eFailed;
            Log(L"driver files: NVIDIA's updater finished the DLSS model after %.1f s (exit code 0x%lX); the driver cache "
                L"%ls it%ls", double(GetTickCount64() - gDlssDownloadStarted) / 1000.0, code,
                fetched ? L"now holds" : L"still lacks", fetched ? L": DLSS runs from the next launch" : L"");
        }
    } catch (...) {}
    const Download now = gDlssDownload;
    ReleaseSRWLockExclusive(&gDownloadLock);
    return now;
}

// Where this process's plug-ins and models come from. The folder is looked at each time (cheap); the cache once.
driver_cache::Plan ThePlan() noexcept
{
    driver_cache::Folder folder;
    try {
        const Paths& paths = ThePaths();
        const auto has = [&](const wchar_t* name) {
            wchar_t path[1100]{};
            return swprintf_s(path, L"%ls\\%ls", paths.folder, name) > 0 && FileExists(path);
        };
        if (paths.folder[0]) {
            folder.interposer = has(kFiles[0]);
            folder.plugins = true;
            for (size_t index = 1; index < 5; ++index)   // sl.common, sl.dlss_g, sl.reflex, sl.pcl
                if (folder.plugins && !has(kFiles[index])) {
                    folder.plugins = false;
                    folder.firstMissingPlugin = kMissing[index];
                }
            folder.dlssgModel = has(kFiles[5]);
            folder.dlssPlugin = has(kDlssFiles[0]);
            folder.dlssModel = has(kDlssFiles[1]);
        }
    } catch (...) { folder = {}; }
    const DriverCache& cache = TheDriverCache();
    driver_cache::Plan plan = driver_cache::Choose(folder, cache.offer, DriverFilesWanted(), cache.driver);
    // The test switch hides downloaded models, so the updater would only find the one it hides (alpha.43), and NGX is
    // not to be sent to them either.
    if (NgxCacheOff()) plan.downloadDlss = plan.askDlss = plan.askDlssg = false;
    return plan;
}

// ---------------------------------------------------------------- the cached models, for NGX (V1.8.1)
// NGX takes them only with the NVIDIA app's DLSS override on (model_override_policy.h). While one of these lives, that
// setting reads "on" to the NGX core for the models the plan names; the reads are counted and logged at its end, since
// they come from inside NGX's own start. The hook is the one the preset choices use, placed here before slInit. Outside
// it, DLSS-G alone is answered for a game that starts NGX itself (AnswerModelOverride).
struct OverrideReads
{
    std::atomic<uint32_t> reads{0}, answered{0};
    std::atomic<int32_t> result{0};
    std::atomic<uint32_t> value{0};
};
OverrideReads gDlssOverride, gDlssgOverride;
std::atomic<uint32_t> gOverrideModels{0};
// Outside the seat's start: whether DLSS-G is answered for a game's own NGX start (AnswerModelOverride).
std::atomic<bool (*)() noexcept> gGameModel{nullptr};

int32_t AnswerOverrideRead(uint32_t id, int32_t result, dlssg_preset::Setting* setting, bool writable,
    HMODULE caller) noexcept
{
    const uint32_t model = model_override::ModelOf(id);
    const bool starting = (gOverrideModels.load(std::memory_order_acquire) & model) != 0;
    if ((!starting && model != model_override::kDlssg) || !setting || !writable || !caller) return result;
    wchar_t path[1024]{};
    const DWORD length = GetModuleFileNameW(caller, path, DWORD(std::size(path)));
    if (!length || length >= std::size(path) || !model_override::NgxCore({path, length})) return result;
    if (!starting) {
        const auto game = gGameModel.load(std::memory_order_acquire);
        if (!game || !game()) return result;
    }
    uint32_t value = 0;
    model_override::DriverValue(id, result, *setting, value);
    const bool answered = model_override::AnswerOn(id, result, *setting);
    if (starting) {   // counted for the report at the end of the start
        OverrideReads& seen = model == model_override::kDlss ? gDlssOverride : gDlssgOverride;
        seen.result.store(result, std::memory_order_relaxed);
        seen.value.store(value, std::memory_order_relaxed);
        seen.reads.fetch_add(1, std::memory_order_relaxed);
        if (answered) seen.answered.fetch_add(1, std::memory_order_relaxed);
    } else {
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            Log(L"cached DLSS-G model: NGX read the NVIDIA app's DLSS override outside the seat's start, for the game's own "
                L"DLSS: %ls (the driver: result %d, value %u); NVIDIA's settings are unchanged",
                answered ? L"answered on" : L"left as it is", result, value);
    }
    return answered ? dlssg_preset::kOk : result;
}

// Both settings, one filter. False: no room in the hook's table.
bool RegisterOverrideFilter() noexcept
{
    return dlssg_preset::SetSettingFilter(model_override::kDlssSetting, &AnswerOverrideRead)
        && dlssg_preset::SetSettingFilter(model_override::kDlssgSetting, &AnswerOverrideRead);
}

// The read hook itself, before NGX reads. RTX 30/20: their own route answers the DLSS-G preset key, never this hook
// (InstallDlssSrDrsHook says the same once the device has picked the family, which is after slInit).
bool PlaceOverrideHook() noexcept
{
    const auto hardware = ampere_provider_arch::Read();
    if (ampere_provider_arch::IsTranslatedRtx(hardware.singleGpuArchitecture, hardware.singleGpuImplementation))
        dlssg_preset::SetNvapiFrameGenerationReads(false);
    return dlssg_preset::Prepare();
}

class CachedModels
{
public:
    explicit CachedModels(const driver_cache::Plan& plan) noexcept
        : models_((plan.askDlss ? model_override::kDlss : 0u) | (plan.askDlssg ? model_override::kDlssg : 0u))
    {
        if (!models_) return;
        const bool filtered = RegisterOverrideFilter();   // in place since startup; this says whether it found room
        const bool hooked = PlaceOverrideHook();
        if (!filtered || !hooked)
            Log(L"cached models: the NVIDIA app's DLSS override cannot be answered for NGX (filter %d, hook %d, failure %u); "
                L"NGX takes them only if it is on", filtered, hooked, dlssg_preset::ReadSnapshot(nullptr).failure);
        readable_ = filtered && hooked;
        gOverrideModels.store(models_, std::memory_order_release);
    }
    ~CachedModels()
    {
        if (!models_) return;
        gOverrideModels.store(0, std::memory_order_release);
        Report(L"DLSS-G", model_override::kDlssg, gDlssgOverride);
        Report(L"DLSS", model_override::kDlss, gDlssOverride);
    }
    CachedModels(const CachedModels&) = delete;
    CachedModels& operator=(const CachedModels&) = delete;
    // The hook was in place, so NGX's reads were all counted.
    bool Readable() const noexcept { return readable_; }

private:
    void Report(const wchar_t* name, uint32_t model, const OverrideReads& seen) const noexcept
    {
        if (!(models_ & model)) return;
        Log(L"cached %ls model: NGX read the NVIDIA app's DLSS override %u times, answered on %u times (the driver's last "
            L"answer: result %d, value %u); NVIDIA's settings are unchanged", name, seen.reads.load(std::memory_order_relaxed),
            seen.answered.load(std::memory_order_relaxed), seen.result.load(std::memory_order_relaxed),
            seen.value.load(std::memory_order_relaxed));
    }
    const uint32_t models_;
    bool readable_ = false;
};

// ---------------------------------------------------------------- copies of the models, for older drivers (olddriver.1)
// The folders NGX is sent to besides the seat's: DLSS-G's and DLSS's, "" for none. Written once, by the start.
std::wstring gModelFolders[2];

bool OfferCopy(size_t index, const std::wstring& source, const wchar_t* name) noexcept
{
    using model_copies::Copy;
    try {
        std::wstring folder = model_copies::Root();
        if (folder.empty() || source.empty()) return false;
        folder += index ? L"\\dlss" : L"\\dlssg";
        const ULONGLONG begun = GetTickCount64();
        DWORD error = 0;
        const Copy copy = model_copies::Keep(source, folder, name, error);
        Log(L"older driver: NGX gets %ls from %ls, %ls (error %lu, %llu ms, from %ls)", name, folder.c_str(),
            copy == Copy::eCurrent ? L"there already" : copy == Copy::eMade ? L"copied now"
                : copy == Copy::eOlder ? L"an earlier copy" : L"which could not be made", error,
            static_cast<unsigned long long>(GetTickCount64() - begun), source.c_str());
        if (copy == Copy::eFailed) return false;
        gModelFolders[index] = std::move(folder);
        return true;
    } catch (...) { return false; }
}

// A model NGX loaded from its copy.
bool InModelFolder(HMODULE library, size_t index) noexcept
{
    wchar_t path[1024]{};
    const DWORD length = GetModuleFileNameW(library, path, DWORD(std::size(path)));
    return length && length < std::size(path) && live_policy::DirectlyIn(path, gModelFolders[index].c_str());
}

// What is in the folder, and what the driver cache offers. The interposer checks its plug-ins' signatures itself, and
// NGX its models'.
void LogFiles(const Paths& paths) noexcept
{
    for (const wchar_t* name : kFiles) {
        wchar_t path[1100]{};
        swprintf_s(path, L"%ls\\%ls", paths.folder, name);
        if (!FileExists(path)) continue;
        unsigned version[4]{};
        if (FileVersion(path, version)) Log(L"file %ls version %u.%u.%u.%u", path, version[0], version[1], version[2], version[3]);
        else Log(L"file %ls version unknown", path);
    }
    const DriverCache& cache = TheDriverCache();
    if (!DriverFilesWanted()) {
        Log(L"driver files off ([SceneFeed] DriverFiles=0): plug-ins and models from the folder only");
        return;
    }
    Log(L"driver cache %ls: plug-ins %ls, sl.dlss %ls, DLSS-G model %ls, DLSS model %ls",
        cache.root.empty() ? L"(none)" : cache.root.c_str(), cache.offer.plugins ? L"yes" : L"no",
        cache.offer.dlssPlugin ? L"yes" : L"no", cache.offer.dlssgModel ? L"yes" : L"no", cache.offer.dlssModel ? L"yes" : L"no");
    const std::wstring* files[] = { &cache.dlssgPlugin, &cache.dlssgModel, &cache.dlssModel };
    for (const std::wstring* file : files) {
        if (file->empty()) continue;
        unsigned version[4]{};
        if (FileVersion(file->c_str(), version))
            Log(L"driver file %ls version %u.%u.%u.%u", file->c_str(), version[0], version[1], version[2], version[3]);
        else Log(L"driver file %ls version unknown", file->c_str());
    }
    // slota.2: the driver's own model and updater.
    const unsigned* v = cache.driverDlssgVersion;
    Log(L"driver folder %ls: own DLSS-G model %ls%ls, updater %ls (driver %u.%02u, GPU architecture 0x%X)%ls",
        cache.driverFolder.empty() ? L"(none in the driver store)" : cache.driverFolder.c_str(),
        cache.driverDlssg.empty() ? L"none" : cache.driver.dlssg ? L"taken " : L"refused by the provider policy ",
        cache.driverDlssg.empty() ? L"" : (std::to_wstring(v[0]) + L"." + std::to_wstring(v[1]) + L"." + std::to_wstring(v[2]) + L"."
            + std::to_wstring(v[3])).c_str(),
        cache.updater.empty() ? L"none" : cache.driver.updater ? L"usable" : L"not usable",
        cache.driverVersion / 100, cache.driverVersion % 100, cache.architecture,
        NgxCacheOff() ? L"; TEST [SceneFeed] NgxCacheOff=1: no downloaded model counts, and NGX is told to leave its cache" : L"");
}

// An sl.interposer.dll that is not the seat's: the game's own Streamline, or another tool's. The mod's hooks serve the
// first one a process loads, and a second slInit beside it would share its plug-ins' state.
bool ForeignInterposer() noexcept
{
    const HMODULE loaded = GetModuleHandleW(kFiles[0]);
    return loaded && loaded != gInterposer.load(std::memory_order_acquire);
}

sl::Result DlssgSupported(ID3D12Device* device) noexcept
{
    LUID luid = device->GetAdapterLuid();
    sl::AdapterInfo adapter{};
    adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
    adapter.deviceLUIDSizeInBytes = sizeof(LUID);
    return gApi.isFeatureSupported(sl::kFeatureDLSS_G, adapter);
}

bool DlssFilesPresent(const char*& why) noexcept
{
    why = "";
    const Paths& paths = ThePaths();
    for (size_t index = 0; index < std::size(kDlssFiles); ++index) {
        wchar_t path[1100]{};
        if (swprintf_s(path, L"%ls\\%ls", paths.folder, kDlssFiles[index]) <= 0 || !FileExists(path)) {
            why = kDlssMissing[index];
            return false;
        }
    }
    return true;
}


void DlssUnavailable(const char* format, ...) noexcept
{
    va_list arguments;
    va_start(arguments, format);
    _vsnprintf_s(gDlssWhyText, std::size(gDlssWhyText), _TRUNCATE, format, arguments);
    va_end(arguments);
    gDlssWhy.store(gDlssWhyText, std::memory_order_release);
    Log(L"DLSS Super Resolution is not available: %hs", gDlssWhyText);
}

// DLSS Super Resolution on the Streamline that just started. Nothing here fails the seat: DLSS-G runs without it,
// and gDlssWhy says what was missing.
void StartDlss(ID3D12Device* device, HMODULE library, bool files, const char* missing) noexcept
{
    if (!files) {
        DlssUnavailable("%s", missing && *missing ? missing : "missing_files");
        return;
    }
    for (const wchar_t* name : kDlssFiles) {
        wchar_t path[1100]{};
        swprintf_s(path, L"%ls\\%ls", ThePaths().folder, name);
        if (!FileExists(path)) continue;
        unsigned version[4]{};
        if (FileVersion(path, version)) Log(L"file %ls version %u.%u.%u.%u", path, version[0], version[1], version[2], version[3]);
        else Log(L"file %ls version unknown", path);
    }
    LUID luid = device->GetAdapterLuid();
    sl::AdapterInfo adapter{};
    adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
    adapter.deviceLUIDSizeInBytes = sizeof(LUID);
    sl::Result result = gApi.isFeatureSupported(sl::kFeatureDLSS, adapter);
    if (result != sl::Result::eOk) {
        Log(L"slIsFeatureSupported(DLSS) returned %hs", ResultName(result));
        DlssUnavailable("dlss_unsupported_0x%x", unsigned(result));
        return;
    }
    if (!Export(library, "slEvaluateFeature", gApi.evaluateFeature)) {
        DlssUnavailable("export_slEvaluateFeature");
        return;
    }
    Export(library, "slFreeResources", gApi.freeResources);
    if (!FeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", gApi.dlssSetOptions, result)) {
        Log(L"slGetFeatureFunction(slDLSSSetOptions) returned %hs", ResultName(result));
        DlssUnavailable("function_slDLSSSetOptions_0x%x", unsigned(result));
        return;
    }
    sl::Result ignored = sl::Result::eOk;
    FeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", gApi.dlssGetOptimalSettings, ignored);
    if (gApi.getFeatureVersion) {
        sl::FeatureVersion version{};
        if (gApi.getFeatureVersion(sl::kFeatureDLSS, version) == sl::Result::eOk)
            Log(L"DLSS Super Resolution versions: Streamline %u.%u.%u, NGX %u.%u.%u", version.versionSL.major,
                version.versionSL.minor, version.versionSL.build, version.versionNGX.major, version.versionNGX.minor,
                version.versionNGX.build);
    }
    gDlssWhy.store("", std::memory_order_release);
    gDlssReady.store(true, std::memory_order_release);
    Log(L"DLSS Super Resolution is available");
}

bool StartLocked(ID3D12Device* device, bool gameDevice) noexcept
{
    const char* missing = "";
    if (!Available(missing)) return Fail("%s", missing);
    const Paths& paths = ThePaths();
    LogFiles(paths);

    wchar_t path[1100]{};
    swprintf_s(path, L"%ls\\%ls", paths.folder, kFiles[0]);
    const HMODULE library = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!library) return Fail("load_interposer_%lu", GetLastError());
    if (!InFolder(library)) {
        FreeLibrary(library);
        return Fail("interposer_path");
    }
    gInterposer.store(library, std::memory_order_release);
    if (mfgunlock::scenefeed::callbacks().interposer_loaded) mfgunlock::scenefeed::callbacks().interposer_loaded(library);

    Api api;
    const char* absent = nullptr;
    const auto need = [&](const char* name, auto*& out) {
        if (!Export(library, name, out) && !absent) absent = name;
    };
    need("slInit", api.init);
    need("slIsFeatureSupported", api.isFeatureSupported);
    need("slGetFeatureFunction", api.getFeatureFunction);
    need("slSetD3DDevice", api.setD3DDevice);
    need("slUpgradeInterface", api.upgradeInterface);
    need("slGetNativeInterface", api.getNativeInterface);
    need("slGetNewFrameToken", api.getNewFrameToken);
    need("slSetConstants", api.setConstants);
    need("slSetTagForFrame", api.setTagForFrame);
    if (absent) return Fail("export_%s", absent);
    Export(library, "slGetFeatureRequirements", api.getFeatureRequirements);
    Export(library, "slGetFeatureVersion", api.getFeatureVersion);
    gApi = api;

    // Manual hooking: Streamline changes nothing on its own, and only the objects made through its proxies are its.
    // Downloaded plug-ins (slota.1): with the driver cache holding the set, Streamline takes it from there (all or
    // nothing, newest first, the build for this GPU) ahead of anything in the folder; downloads stay allowed so NGX
    // keeps the cache current. With [SceneFeed] DriverFiles=0 no OTA flag is set and the folder is used as before.
    // No log file: warnings and errors come to the mod's log.
    static const wchar_t* pluginPaths[3];
    uint32_t pathCount = 0;
    // DLSS Super Resolution last, and only counted in when its plug-in and model are there (the plan says where).
    static const sl::Feature features[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS };
    const driver_cache::Plan plan = ThePlan();
    const bool dlssFiles = plan.dlss;
    const char* dlssMissing = dlssFiles ? "" : "dlss_not_downloaded";
    // alpha.43: no DLSS model anywhere: NVIDIA's updater fetches it, and DLSS runs from the next launch.
    if (!dlssFiles && plan.downloadDlss) dlssMissing = driver_cache::DlssDownloadReason(DlssDownloadStep());
    else if (!dlssFiles && !plan.driverPlugins) DlssFilesPresent(dlssMissing);
    Log(L"plug-ins from %ls, downloads %ls, DLSS Super Resolution %ls", plan.driverPlugins ? L"the driver cache" : L"the folder",
        plan.allowDownload ? L"allowed" : L"off", dlssFiles ? L"included" : L"not included");
    // slota.2: no DLSS-G model downloaded or in the folder. NGX takes the driver's own (its fallback for an app that
    // ships none); the loaded-module line for nvngx_dlssg.dll shows which it took.
    if (plan.driverDlssg) {
        const unsigned* v = TheDriverCache().driverDlssgVersion;
        Log(L"DLSS-G model: none downloaded or in the folder; NGX's fallback is the driver's own %ls (%u.%u.%u.%u)",
            TheDriverCache().driverDlssg.c_str(), v[0], v[1], v[2], v[3]);
    }
    if (NgxCacheOff()) {
        const BOOL set = SetEnvironmentVariableW(L"__NGX_DISABLE_UPDATER", L"1");
        Log(L"TEST [SceneFeed] NgxCacheOff=1: __NGX_DISABLE_UPDATER=1 %ls for this process before slInit",
            set ? L"set" : L"could not be set");
    }
    // olddriver.1: an older NGX core gets copies of the models the folder lacks. Streamline gives NGX all of these folders,
    // but asks it what DLSS-G needs with the last one alone (or the first with plug-ins), so DLSS-G's goes last.
    const DriverCache& cache = TheDriverCache();
    const driver_cache::Copies copies = driver_cache::CopiesFor(plan, cache.driverVersion);
    if (copies.dlss && OfferCopy(1, cache.dlssModel, kDlssFiles[1])) pluginPaths[pathCount++] = gModelFolders[1].c_str();
    pluginPaths[pathCount++] = paths.folder;
    if (copies.dlssg && OfferCopy(0, cache.dlssgModel.empty() ? cache.driverDlssg : cache.dlssgModel, kFiles[5]))
        pluginPaths[pathCount++] = gModelFolders[0].c_str();
    sl::Preferences preferences{};
    preferences.showConsole = false;
    preferences.logLevel = sl::LogLevel::eDefault;
    preferences.pathsToPlugins = pluginPaths;
    preferences.numPathsToPlugins = pathCount;
    preferences.pathToLogsAndData = nullptr;
    preferences.logMessageCallback = &OnStreamlineLog;
    preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking
        | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    if (plan.allowDownload) preferences.flags |= sl::PreferenceFlags::eAllowOTA;
    if (plan.driverPlugins) preferences.flags |= sl::PreferenceFlags::eLoadDownloadedPlugins;
    preferences.featuresToLoad = features;
    preferences.numFeaturesToLoad = uint32_t(std::size(features)) - (dlssFiles ? 0u : 1u);
    preferences.applicationId = 0;
    preferences.engine = sl::EngineType::eCustom;
    preferences.engineVersion = kEngineVersion;
    preferences.projectId = kProjectId;
    preferences.renderAPI = sl::RenderAPI::eD3D12;
    // NGX picks its models inside slInit and slSetD3DDevice: the cached ones are open to it until this start is over.
    const CachedModels cachedModels(plan);
    // startnote.1: DLSS-G refused. On an older driver for want of a model in the folder, which the menu then says.
    const auto refused = [&](sl::Result why) noexcept {
        const uint32_t driver = cache.driverVersion;
        if ((why == sl::Result::eErrorFeatureNotSupported || why == sl::Result::eErrorNoSupportedAdapterFound)
            && driver_cache::NeedsModelInFolder(!plan.askDlssg || !gModelFolders[0].empty(), cachedModels.Readable(),
                gDlssgOverride.reads.load(std::memory_order_relaxed), driver)) {
            Log(L"driver %u.%02u takes no downloaded DLSS-G model without an nvngx_dlssg.dll in the folder (%u.%02u does)",
                driver / 100, driver % 100, driver_cache::kModelFromCacheDriver / 100, driver_cache::kModelFromCacheDriver % 100);
            return Fail("driver_needs_model_0x%x", unsigned(why));
        }
        return Fail("dlssg_unsupported_0x%x", unsigned(why));
    };
    sl::Result result = gApi.init(preferences, sl::kSDKVersion);
    if (result != sl::Result::eOk) {
        Log(L"slInit returned %hs", ResultName(result));
        return Fail("init_0x%x", unsigned(result));
    }

    // Before the device is handed over, so a system that cannot run DLSS-G (no hardware scheduling, an old driver,
    // another vendor's adapter) never has Streamline's plug-ins on the game's device.
    result = DlssgSupported(device);
    if (result != sl::Result::eOk) {
        Log(L"DLSS-G is not supported on the device's adapter: %hs", ResultName(result));
        return refused(result);
    }

    result = gApi.setD3DDevice(device);
    if (result != sl::Result::eOk) {
        Log(L"slSetD3DDevice returned %hs", ResultName(result));
        return Fail("set_device_0x%x", unsigned(result));
    }
    // Streamline and its plug-ins keep the device from here on, whatever happens below.
    device->AddRef();

    // The set of supported features can shrink once the plug-ins have seen the device.
    result = DlssgSupported(device);
    if (result != sl::Result::eOk) {
        Log(L"DLSS-G is not supported on the device: %hs", ResultName(result));
        return refused(result);
    }
    gSupported.store(true, std::memory_order_relaxed);

    if (gApi.getFeatureRequirements) {
        sl::FeatureRequirements requirements{};
        if (gApi.getFeatureRequirements(sl::kFeatureDLSS_G, requirements) == sl::Result::eOk)
            Log(L"DLSS-G requirements: hardware scheduling %ls, v-sync off %ls, viewports %u, driver %u.%u.%u (needs %u.%u.%u), "
                L"OS %u.%u.%u (needs %u.%u.%u)",
                (requirements.flags & sl::FeatureRequirementFlags::eHardwareSchedulingRequired) ? L"required" : L"not required",
                (requirements.flags & sl::FeatureRequirementFlags::eVSyncOffRequired) ? L"required" : L"not required",
                requirements.maxNumViewports, requirements.driverVersionDetected.major, requirements.driverVersionDetected.minor,
                requirements.driverVersionDetected.build, requirements.driverVersionRequired.major,
                requirements.driverVersionRequired.minor, requirements.driverVersionRequired.build,
                requirements.osVersionDetected.major, requirements.osVersionDetected.minor, requirements.osVersionDetected.build,
                requirements.osVersionRequired.major, requirements.osVersionRequired.minor, requirements.osVersionRequired.build);
    }
    if (gApi.getFeatureVersion) {
        sl::FeatureVersion version{};
        if (gApi.getFeatureVersion(sl::kFeatureDLSS_G, version) == sl::Result::eOk)
            Log(L"DLSS-G versions: Streamline %u.%u.%u, NGX %u.%u.%u", version.versionSL.major, version.versionSL.minor,
                version.versionSL.build, version.versionNGX.major, version.versionNGX.minor, version.versionNGX.build);
    }

    const char* unresolved = nullptr;
    const auto function = [&](sl::Feature feature, const char* name, auto*& out) {
        if (!unresolved && !FeatureFunction(feature, name, out, result)) unresolved = name;
    };
    function(sl::kFeatureDLSS_G, "slDLSSGSetOptions", gApi.dlssgSetOptions);
    function(sl::kFeatureDLSS_G, "slDLSSGGetState", gApi.dlssgGetState);
    function(sl::kFeatureReflex, "slReflexSetOptions", gApi.reflexSetOptions);
    function(sl::kFeatureReflex, "slReflexSleep", gApi.reflexSleep);
    function(sl::kFeaturePCL, "slPCLSetMarker", gApi.pclSetMarker);
    if (unresolved) {
        Log(L"slGetFeatureFunction(%hs) returned %hs", unresolved, ResultName(result));
        return Fail("function_%s_0x%x", unresolved, unsigned(result));
    }

    // Streamline's device proxy, for command queue creation only. Inside an internal scope, as for the factory: the
    // mod's own hook on slUpgradeInterface leaves the result alone there.
    ID3D12Device* proxy = device;
    {
        single_overlay::InternalScope internal;
        result = gApi.upgradeInterface(reinterpret_cast<void**>(&proxy));
    }
    if (result != sl::Result::eOk || !proxy || proxy == device) {
        Log(L"slUpgradeInterface(device) returned %hs%ls", ResultName(result), proxy == device ? L" and no proxy" : L"");
        return Fail("upgrade_device_0x%x", unsigned(result));
    }
    gProxyDevice = proxy;

    // DLSS-G needs Reflex on, and slReflexSetOptions called at least once.
    sl::ReflexOptions reflex{};
    reflex.mode = sl::ReflexMode::eLowLatency;
    result = gApi.reflexSetOptions(reflex);
    if (result != sl::Result::eOk) {
        Log(L"slReflexSetOptions returned %hs", ResultName(result));
        return Fail("reflex_options_0x%x", unsigned(result));
    }

    // pclping.1: the message a latency tool's ping comes in as. Without it only the tool's PC latency stays empty.
    PFun_slPCLGetState* pclGetState = nullptr;
    sl::PCLState pclState{};
    pclState.statsWindowMessage = 0;
    sl::Result pclResult = sl::Result::eOk;
    if (FeatureFunction(sl::kFeaturePCL, "slPCLGetState", pclGetState, pclResult)) pclResult = pclGetState(pclState);
    if (pclResult == sl::Result::eOk && pclState.statsWindowMessage)
        single_overlay::WatchMessage(pclState.statsWindowMessage, &PingSeen);
    else Log(L"slPCLGetState returned %hs, message %u: latency tools get no PC latency", ResultName(pclResult),
        pclState.statsWindowMessage);

    StartDlss(device, library, dlssFiles, dlssMissing);

    gDevice = device;
    // The proxy as ID3D12Device9, for a game that creates its queue with CreateCommandQueue1. Null when the device
    // has no such interface; such a creation then stays native.
    proxy->QueryInterface(IID_PPV_ARGS(&gProxyDevice9));
    const wchar_t* hook = L"not asked for";
    // Placed by WatchDevice already when the start came from the game's first queue; placed here for a start at swap
    // chain creation. Not placing it is not a failure: a chain created on a native queue is one Streamline accepts.
    if (gameDevice) hook = RouteGameQueues(device) ? L"in place" : L"NOT in place";
    Log(L"started on device %p from %ls: engine=custom/%hs project=%hs application=0, queue hook %ls, CreateCommandQueue1 %ls",
        static_cast<void*>(device), paths.folder, kEngineVersion, kProjectId, hook, gProxyDevice9 ? L"proxied" : L"native");
    // The menu's output rate from DLSS-G's own presented count from now on (present_counter.h): the bridge's chains do
    // not count the generated presents where the menu reads them.
    frame_telemetry::PreferDlssgPresented(true);
    return true;
}

// ---------------------------------------------------------------- frames
// seatlatency.1: the seat's markers are the only Reflex markers a SceneFeed game has, so the menu's Latency row
// (latency_probe.h) times them, stamped before they are forwarded as the game's own are through the marker wrap. The
// seat calls its private Streamline's functions directly, which that wrap never sees: before this the row said "the
// game sends no Reflex markers" in every SceneFeed game. The frame id is the one behind the token (slGetNewFrameToken
// was given it).
void Marker(Frame& frame, sl::PCLMarker marker, const char* call) noexcept
{
    if (!frame.token) return;
    latency_probe::Marker(uint32_t(marker), frame.index, latency_probe::kSourceSeat);
    Note(call, gApi.pclSetMarker(marker, *frame.token));
}

// The ping marker, when this is the frame that picked the message up. The game has no Reflex to send it.
void AnswerPing(Frame& frame) noexcept
{
    if (!frame.token || !gPing.Take(frame.index)) return;
    Marker(frame, sl::PCLMarker::ePCLatencyPing, "slPCLSetMarker(ePCLatencyPing)");
    static bool logged = false; // under Frame::mutex
    if (logged) return;
    logged = true;
    Log(L"a latency tool is recording: its pings are answered from frame %u on", frame.index);
}

// The next frame: its token, the Reflex sleep when it follows a present, and its simulation start.
void BeginFrame(Frame& frame, bool sleep) noexcept
{
    frame.submitMarked = false;
    frame.constantsSet = false;
    frame.tagged = false;
    gSubmitPending.store(true, std::memory_order_relaxed);
    const uint32_t index = ++frame.index;
    sl::FrameToken* token = nullptr;
    const sl::Result result = gApi.getNewFrameToken(token, &index);
    Note("slGetNewFrameToken", result);
    frame.token = result == sl::Result::eOk ? token : nullptr;
    if (!frame.token) return;
    if (sleep) Note("slReflexSleep", gApi.reflexSleep(*frame.token));
    Marker(frame, sl::PCLMarker::eSimulationStart, "slPCLSetMarker(eSimulationStart)");
    gPing.FrameBegan(frame.index, GetCurrentThreadId());
    AnswerPing(frame);
}

// Simulation end and render-submit start, once per frame. The first frame after a chain was created (or let go) has
// no token yet: it starts here, without a sleep.
void MarkSubmit(Frame& frame) noexcept
{
    if (!frame.token) BeginFrame(frame, false);
    if (!frame.token || frame.submitMarked) return;
    Marker(frame, sl::PCLMarker::eSimulationEnd, "slPCLSetMarker(eSimulationEnd)");
    Marker(frame, sl::PCLMarker::eRenderSubmitStart, "slPCLSetMarker(eRenderSubmitStart)");
    frame.submitMarked = true;
    gSubmitPending.store(false, std::memory_order_relaxed);
}

sl::float4x4 Rows(const float values[16]) noexcept
{
    sl::float4x4 out;
    for (uint32_t row = 0; row < 4; ++row)
        out[row] = sl::float4(values[row * 4], values[row * 4 + 1], values[row * 4 + 2], values[row * 4 + 3]);
    return out;
}

// The frame's camera from the feed, taken with its other constants (once per frame).
void TakeCamera(Frame& frame, const live::FeedFrame* feed) noexcept
{
    frame.cameraKnown = feed && feed->cameraKnown;
    frame.cameraScreen = feed && feed->screenDepth && feed->screenMotion;
    frame.cameraAge = frame.cameraKnown ? feed->cameraAge : 0;
    if (frame.cameraKnown) std::memcpy(frame.camera, feed->camera, sizeof(frame.camera));
    frame.generatorFov = feed ? feed->generatorFov : -1.0f;
    frame.generatorFovGame = feed && feed->generatorFovGame;
    frame.generatorPose = !feed || feed->generatorPose;
}

// ClipToPrevClip and PrevClipToClip from the composer's fit (live::FeedFrame::camera), as Streamline takes them: row
// major for row vectors (clipToPrevClip = clipToView * viewToViewPrev * viewToClipPrev); camera_matrix.h has the
// arithmetic (shared with the OptiScaler FG input). False: the fit has no inverse; the frame is told the camera stood
// still.
bool FittedCamera(const Frame& frame, float toPrevious[16], float fromPrevious[16]) noexcept
{
    return camera_matrix::FittedCamera(frame.camera, frame.cameraScreen, toPrevious, fromPrevious);
}

// The camera the XeFG host gives its generator for inputs without matrices: identity view and a left-handed
// perspective projection over the output aspect, all motion in the vectors (pixels at `motionWidth` x
// `motionHeight`, scaled to Streamline's [-1, 1]). Clip space maps onto the previous frame's through the composer's
// fitted camera motion when the frame has one (FittedCamera; alpha.18), else unchanged, a camera standing still
// ([SceneFeed] GeneratorCamera=0 always). Every field DLSS-G reads has a value; right, up and forward are one
// orthonormal basis.
void SetConstants(Frame& frame, uint32_t motionWidth, uint32_t motionHeight) noexcept
{
    if (frame.constantsSet || !frame.token || !motionWidth || !motionHeight) return;
    const uint32_t outputWidth = frame.width ? frame.width : motionWidth;
    const uint32_t outputHeight = frame.height ? frame.height : motionHeight;
    const float aspect = float(outputWidth) / float(outputHeight);
    // The vertical field of view (camfov.1): set by GeneratorFov, else estimated from the turns of the fits that came
    // back (sampled whatever the switch says, for the log), else the stand-in of 60 degrees.
    if (frame.cameraKnown && (!gLensLastSet || std::memcmp(gLensLast, frame.camera, sizeof(gLensLast)))) {
        std::memcpy(gLensLast, frame.camera, sizeof(gLensLast));
        gLensLastSet = true;
        gLens.Add(live_policy::SampleLens(frame.camera, frame.inverted, double(aspect)));
        gLensTurns.store(gLens.Total(), std::memory_order_relaxed);
        if (gLens.Known()) gLensEstimateDegrees.store(float(gLens.FovY() * 180.0 / 3.14159265358979323846), std::memory_order_relaxed);
    }
    float fov = kCameraFov;
    const char* source = "stand-in";
    if (frame.generatorFov > 0.0f) {
        fov = frame.generatorFov;
        source = frame.generatorFovGame ? "game" : "set";
    } else if (frame.generatorFov < 0.0f && gLens.Known()) {
        fov = float(gLens.FovY());
        source = "estimate";
    }
    gLensFovDegrees.store(float(double(fov) * 180.0 / 3.14159265358979323846), std::memory_order_relaxed);
    gLensSource.store(source, std::memory_order_relaxed);
    float projection[16]{}, inverse[16]{};
    if (!camera_matrix::Projection(aspect, fov, frame.inverted, projection, inverse)) return;
    const float x = projection[0], y = projection[5];   // the lens, for the pose below
    static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    float toPrevious[16]{}, fromPrevious[16]{};
    const bool fitted = frame.cameraKnown && FittedCamera(frame, toPrevious, fromPrevious);
    if (fitted) {
        gCameraFitted.fetch_add(1, std::memory_order_relaxed);
        gCameraAges.fetch_add(frame.cameraAge, std::memory_order_relaxed);
    } else (frame.cameraKnown ? gCameraRefused : gCameraStill).fetch_add(1, std::memory_order_relaxed);
    // The pose (camfov.1): the camera's step this frame, as the ClipToPrevClip it is told (turned with the copies),
    // in the view space of this projection, added to where it stood.
    if (fitted && frame.generatorPose) {
        float c[11]{};
        std::memcpy(c, frame.camera, sizeof(c));
        if (frame.cameraScreen)
            for (const int k : {1, 4, 6, 7, 9}) c[k] = -c[k];
        double turn[3][3]{}, move[3]{};
        if (live_policy::CameraStep(c, frame.inverted, double(x), double(y), double(kCameraNear), turn, move)) {
            const double moved = std::sqrt(move[0] * move[0] + move[1] * move[1] + move[2] * move[2]);
            const double cosine = 0.5 * (turn[0][0] + turn[1][1] + turn[2][2] - 1.0);
            if (moved <= kPoseMaxMove * double(kCameraNear) && cosine >= std::cos(kPoseMaxTurn)) {
                gPose.Step(turn, move);
                gPoseSteps.fetch_add(1, std::memory_order_relaxed);
                for (int i = 0; i < 3; ++i) {
                    gPosePosition[i].store(float(gPose.p[i]), std::memory_order_relaxed);
                    gPoseForward[i].store(float(gPose.r[i][2]), std::memory_order_relaxed);
                }
            }
        }
    }

    sl::Constants constants{};
    constants.cameraViewToClip = Rows(projection);
    constants.clipToCameraView = Rows(inverse);
    constants.clipToLensClip = Rows(identity);
    constants.clipToPrevClip = Rows(fitted ? toPrevious : identity);
    constants.prevClipToClip = Rows(fitted ? fromPrevious : identity);
    // The observer's viewport jitter (zero unless DLSS runs): pixels of the depth and vectors, which is also the
    // size DLSS reads its image at.
    constants.jitterOffset = sl::float2(frame.jitterX, frame.jitterY);
    constants.mvecScale = sl::float2(1.0f / float(motionWidth), 1.0f / float(motionHeight));
    constants.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    constants.cameraPos = sl::float3(0.0f, 0.0f, 0.0f);
    constants.cameraUp = sl::float3(0.0f, 1.0f, 0.0f);
    constants.cameraRight = sl::float3(1.0f, 0.0f, 0.0f);
    constants.cameraFwd = sl::float3(0.0f, 0.0f, 1.0f);
    if (frame.generatorPose) {
        // World from view: the pose's columns are the camera's right, up and forward.
        const auto& r = gPose.r;
        constants.cameraPos = sl::float3(float(gPose.p[0]), float(gPose.p[1]), float(gPose.p[2]));
        constants.cameraRight = sl::float3(float(r[0][0]), float(r[1][0]), float(r[2][0]));
        constants.cameraUp = sl::float3(float(r[0][1]), float(r[1][1]), float(r[2][1]));
        constants.cameraFwd = sl::float3(float(r[0][2]), float(r[1][2]), float(r[2][2]));
    }
    constants.cameraNear = kCameraNear;
    constants.cameraFar = kCameraFar;
    constants.cameraFOV = fov;
    constants.cameraAspectRatio = aspect;
    constants.motionVectorsInvalidValue = 0.0f;
    constants.depthInverted = frame.inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    constants.cameraMotionIncluded = sl::Boolean::eTrue;
    constants.motionVectors3D = sl::Boolean::eFalse;
    constants.reset = frame.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    constants.orthographicProjection = sl::Boolean::eFalse;
    constants.motionVectorsDilated = sl::Boolean::eFalse;
    constants.motionVectorsJittered = sl::Boolean::eFalse;
    const auto result = gApi.setConstants(constants, *frame.token, Viewport());
    Note("slSetConstants", result);
    frame.constantsSet = result == sl::Result::eOk;
}

bool Tag(Frame& frame, ID3D12GraphicsCommandList* list, const live::FeedFrame& feed) noexcept
{
    sl::Extent extent{};
    extent.width = feed.width;
    extent.height = feed.height;
    const uint32_t state = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    sl::Resource depth(sl::ResourceType::eTex2d, feed.depth, state);
    sl::Resource motion(sl::ResourceType::eTex2d, feed.motion, state);
    depth.flags = 0;     // the one member the type leaves unset
    motion.flags = 0;
    sl::ResourceTag tags[4] = {
        sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent),
        sl::ResourceTag(&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent),
        {}, {},
    };
    uint32_t count = 2;
    // V1.8 game inputs: a taken-over frame generation's HUD-less image and interface (with alpha), at their own sizes.
    sl::Resource hudless(sl::ResourceType::eTex2d, feed.hudless, feed.hudlessState);
    sl::Resource ui(sl::ResourceType::eTex2d, feed.ui, feed.uiState);
    hudless.flags = 0;
    ui.flags = 0;
    sl::Extent hudlessExtent{}, uiExtent{};
    if (feed.hudless) {
        const D3D12_RESOURCE_DESC desc = feed.hudless->GetDesc();
        hudlessExtent.width = uint32_t(desc.Width);
        hudlessExtent.height = desc.Height;
        tags[count++] = sl::ResourceTag(&hudless, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &hudlessExtent);
    }
    if (feed.ui) {
        const D3D12_RESOURCE_DESC desc = feed.ui->GetDesc();
        uiExtent.width = uint32_t(desc.Width);
        uiExtent.height = desc.Height;
        tags[count++] = sl::ResourceTag(&ui, sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eValidUntilPresent, &uiExtent);
    }
    const sl::Result result = gApi.setTagForFrame(*frame.token, Viewport(), tags, count, list);
    Note("slSetTagForFrame", result);
    return result == sl::Result::eOk;
}

// Null tags: Streamline lets go of the last frame's textures.
void ClearTags(Frame& frame) noexcept
{
    sl::ResourceTag cleared[4] = {
        sl::ResourceTag(nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, nullptr),
        sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, nullptr),
        sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, nullptr),
        sl::ResourceTag(nullptr, sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eValidUntilPresent, nullptr),
    };
    Note("slSetTagForFrame(null)", gApi.setTagForFrame(*frame.token, Viewport(), cleared, 4, nullptr));
}

// DLSS-G on with one generated frame, or off with its resources retained (coming back is then free of the stutter of
// allocating them again). Takes effect at the next present.
void SetGeneration(Frame& frame, bool on, const char* reason, bool retain = true) noexcept
{
    sl::DLSSGOptions options{};
    options.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    options.numFramesToGenerate = 1;
    if (retain) options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    options.onErrorCallback = &OnApiError;
    const sl::Result result = gApi.dlssgSetOptions(Viewport(), options);
    Note(on ? "slDLSSGSetOptions(on)" : "slDLSSGSetOptions(off)", result);
    if (result != sl::Result::eOk) return;  // Keep the last accepted state. A refused Off is not a confirmed stop.
    const bool asked = on;
    if (asked == frame.on) return;
    frame.on = asked;
    gOn.store(asked, std::memory_order_relaxed);
    // Inputs that come and go would make this a line every few frames.
    const uint32_t count = frame.transitions++;
    if (count < 24 || (count % 256) == 0)
        Log(L"DLSS-G asked %ls (%hs), change %u", asked ? L"on" : L"off", reason, count + 1);
}

void DescribeStatus(uint32_t bits, wchar_t* text, size_t count) noexcept
{
    struct Name { sl::DLSSGStatus bit; const wchar_t* name; };
    static const Name names[] = {
        { sl::DLSSGStatus::eFailResolutionTooLow, L"eFailResolutionTooLow" },
        { sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime, L"eFailReflexNotDetectedAtRuntime" },
        { sl::DLSSGStatus::eFailHDRFormatNotSupported, L"eFailHDRFormatNotSupported" },
        { sl::DLSSGStatus::eFailCommonConstantsInvalid, L"eFailCommonConstantsInvalid" },
        { sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled, L"eFailGetCurrentBackBufferIndexNotCalled" },
    };
    if (!bits) {
        wcscpy_s(text, count, L"eOk");
        return;
    }
    text[0] = 0;
    uint32_t rest = bits;
    for (const Name& entry : names) {
        const uint32_t bit = uint32_t(entry.bit);
        if (!(bits & bit)) continue;
        if (text[0]) wcscat_s(text, count, L"+");
        wcscat_s(text, count, entry.name);
        rest &= ~bit;
    }
    if (rest) {
        wchar_t other[24]{};
        swprintf_s(other, L"%ls0x%X", text[0] ? L"+" : L"", rest);
        wcscat_s(text, count, other);
    }
}

// Every frame, on the presenting thread after its present returned (slDLSSGGetState is not safe beside a present).
// The query goes through the mod's options hook, which samples DLSS-G's presented batch for the menu's FPS row: the
// row needs one sample per real frame (present_counter.h DlssgPresentedRateMilli). Once a second was too few (alpha.22
// in Fallen Order: "DLSS unavailable"). Streamline's present errors are still looked at about once a second.
void PollState(Frame& frame) noexcept
{
    const uint64_t now = GetTickCount64();
    if (!frame.polledMs || now - frame.polledMs >= kStatePollMs) {
        frame.polledMs = now;
        const int32_t error = gApiError.exchange(0, std::memory_order_relaxed);
        if (error && error != frame.apiErrorLogged) {
            frame.apiErrorLogged = error;
            Log(L"Streamline's present reported 0x%08X", unsigned(error));
        }
    }
    sl::DLSSGState state{};
    const sl::Result result = gApi.dlssgGetState(Viewport(), state, nullptr);
    Note("slDLSSGGetState", result);
    if (result != sl::Result::eOk) return;
    // The menu's output rate: this real frame's presented batch, one sample a real frame (alpha.26; present_counter.h
    // SeatPresentedRateMilli). Sampled through the options hook alone it came out unavailable in Fallen Order.
    frame_telemetry::SeatDlssgPresented(state.numFramesActuallyPresented);
    const uint32_t bits = uint32_t(state.status);
    gStatusBits.store(bits, std::memory_order_relaxed);
    gPresented.store(state.numFramesActuallyPresented, std::memory_order_relaxed);
    gMaxGenerated.store(state.numFramesToGenerateMax, std::memory_order_relaxed);
    if (bits == frame.statusLogged) return;
    frame.statusLogged = bits;
    wchar_t names[256]{};
    DescribeStatus(bits, names, std::size(names));
    Log(L"DLSS-G status 0x%X (%ls): presented=%u max generated=%u min size=%u asked %ls", bits, names,
        state.numFramesActuallyPresented, state.numFramesToGenerateMax, state.minWidthOrHeight, frame.on ? L"on" : L"off");
}

// The frame the presenting thread is finishing: a present that never reported back is closed, and the frame's
// simulation-end and render-submit-start markers go out if nothing sent them yet. False: there is no frame token.
bool OpenFrame(Frame& frame) noexcept
{
    if (frame.presentOpen) {
        // The last present never reported back: its frame ends here.
        frame.taggedRun = 0;
        Marker(frame, sl::PCLMarker::ePresentEnd, "slPCLSetMarker(ePresentEnd)");
        frame.presentOpen = false;
        BeginFrame(frame, false);
    }
    MarkSubmit(frame);
    return frame.token != nullptr;
}

std::atomic<bool> gDlssResend{false};

sl::DLSSMode DlssModeOf(live_policy::DlssQuality quality) noexcept
{
    switch (quality) {
    case live_policy::DlssQuality::eDlaa: return sl::DLSSMode::eDLAA;
    case live_policy::DlssQuality::eQuality: return sl::DLSSMode::eMaxQuality;
    case live_policy::DlssQuality::eBalanced: return sl::DLSSMode::eBalanced;
    case live_policy::DlssQuality::ePerformance: return sl::DLSSMode::eMaxPerformance;
    case live_policy::DlssQuality::eUltraPerformance: return sl::DLSSMode::eUltraPerformance;
    default: return sl::DLSSMode::eOff;
    }
}

// DLSS options, sent when they differ from the last ones sent: Streamline makes the feature again when the mode or
// the output size changes.
bool SetDlssOptions(Frame& frame, const Upscale& upscale, sl::DLSSMode mode) noexcept
{
    // MFG Unlock: its preset choice goes in through the hook on slDLSSSetOptions, so a change is a new send.
    if (gDlssResend.exchange(false, std::memory_order_acq_rel)) frame.dlssMode = UINT32_MAX;
    if (frame.dlssMode == uint32_t(mode) && frame.dlssOutputWidth == upscale.outputWidth
        && frame.dlssOutputHeight == upscale.outputHeight && frame.dlssHdr == upscale.hdr)
        return true;
    sl::DLSSOptions options{};
    options.mode = mode;
    options.outputWidth = upscale.outputWidth;
    options.outputHeight = upscale.outputHeight;
    // The finished frame is display-referred unless the chain is a float one. Exposure is DLSS's own to find.
    options.colorBuffersHDR = upscale.hdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    options.useAutoExposure = sl::Boolean::eTrue;
    const sl::Result result = gApi.dlssSetOptions(Viewport(), options);
    Note("slDLSSSetOptions", result);
    if (result != sl::Result::eOk) {
        frame.dlssMode = UINT32_MAX;
        return false;
    }
    frame.dlssMode = uint32_t(mode);
    frame.dlssOutputWidth = upscale.outputWidth;
    frame.dlssOutputHeight = upscale.outputHeight;
    frame.dlssHdr = upscale.hdr;
    // What Streamline would have a game render at for this mode. The seat does not choose the size (the game did);
    // an image outside the range is still tried, and the log says so.
    sl::DLSSOptimalSettings optimal{};
    const bool known = gApi.dlssGetOptimalSettings && gApi.dlssGetOptimalSettings(options, optimal) == sl::Result::eOk;
    const bool outside = known && optimal.renderWidthMax && optimal.renderHeightMax
        && (upscale.renderWidth < optimal.renderWidthMin || upscale.renderWidth > optimal.renderWidthMax
            || upscale.renderHeight < optimal.renderHeightMin || upscale.renderHeight > optimal.renderHeightMax);
    Log(L"DLSS %hs: %ux%u -> %ux%u hdr=%d; Streamline's optimal input %ux%u, accepted %ux%u to %ux%u%ls", live_policy::DlssQualityName(upscale.quality),
        upscale.renderWidth, upscale.renderHeight, upscale.outputWidth, upscale.outputHeight, int(upscale.hdr),
        optimal.optimalRenderWidth, optimal.optimalRenderHeight, optimal.renderWidthMin, optimal.renderHeightMin,
        optimal.renderWidthMax, optimal.renderHeightMax,
        !known ? L" (not reported)" : outside ? L" (THE INPUT IS OUTSIDE THAT RANGE)" : L"");
    return true;
}

// A chain came or went, or its frames stopped: the next frame starts from nothing.
void ResetFrames(Frame& frame) noexcept
{
    frame.token = nullptr;
    frame.submitMarked = false;
    frame.constantsSet = false;
    frame.tagged = false;
    frame.presentOpen = false;
    frame.tagsSet = false;
    frame.taggedRun = 0;
    gSubmitPending.store(true, std::memory_order_relaxed);
    gPing.FrameClosed();
}
}

// ---------------------------------------------------------------- the interface
const wchar_t* Folder() noexcept
{
    return ThePaths().folder;
}

bool OwnsRuntime(HMODULE module, const wchar_t* name) noexcept
{
    if (!module || !name || !Started()) return false;
    if (!_wcsicmp(name, kFiles[0])) return module == gInterposer.load(std::memory_order_acquire);
    const bool model = !_wcsicmp(name, kFiles[5]);
    if (!model && _wcsicmp(name, kDlssFiles[1])) return false;
    if (InFolder(module) || InModelFolder(module, model ? 0 : 1)) return true;
    // A model NGX chose during our start may be outside the folder. Require the exact observed module and
    // the selected driver or cache file. A pre-existing model or an unrelated load is not the seat's; live.cpp then
    // asks whether it is the game's.
    if (!model || module != gModelAtStart || !DriverFilesWanted()) return false;
    wchar_t path[2048]{};
    const DWORD n = GetModuleFileNameW(module, path, DWORD(std::size(path)));
    if (!n || n >= std::size(path)) return false;
    const auto& cache = TheDriverCache();
    return (cache.offer.dlssgModel && !_wcsicmp(path, cache.dlssgModel.c_str()))
        || (ThePlan().driverDlssg && !_wcsicmp(path, cache.driverDlssg.c_str()));
}

bool Available(const char*& why) noexcept
{
    why = "";
    const Paths& paths = ThePaths();
    if (!paths.folder[0] || !DirectoryExists(paths.folder)) {
        why = "no_folder";
        return false;
    }
    const driver_cache::Plan plan = ThePlan();
    if (!plan.usable) {
        // slota.2: the plug-ins nowhere: NVIDIA's updater fetches them, and `why` follows it.
        why = plan.download ? driver_cache::DownloadReason(DownloadStep()) : plan.missing;
        if (plan.downloadDlss) DlssDownloadStep();   // alpha.43: the DLSS model too, after the plug-ins
        return false;
    }
    if (ForeignInterposer()) {
        why = "game_streamline";
        return false;
    }
    return true;
}

bool ModelFromCache() noexcept
{
    if (single_overlay::native::InsideLoader()) return false;
    const driver_cache::Plan plan = ThePlan();
    return plan.usable && plan.askDlssg && TheDriverCache().offer.dlssgModel;
}

void PrepareModelOverride() noexcept
{
    if (single_overlay::native::InsideLoader()) return;
    PlaceOverrideHook();
}

void AnswerModelOverride(bool (*game)() noexcept) noexcept
{
    gGameModel.store(game, std::memory_order_release);
    RegisterOverrideFilter();
}

void WatchDevice(ID3D12Device* device, FirstQueue ask) noexcept
{
    // Started or failed: there is nothing left to ask. Nothing of Streamline is touched here.
    if (!device || gState.load(std::memory_order_acquire) != kIdle || single_overlay::native::InsideLoader()) return;
    try {
        if (ask) gAsk.store(ask, std::memory_order_release);
        // Without the hook the device is not watched; the seat can still start at swap chain creation.
        if (EnsureQueueHooks(device)) Watch(device);
    } catch (...) {}
}

bool Start(ID3D12Device* device, bool gameDevice, const char*& why) noexcept
{
    why = "";
    // Refusals that tried nothing do not use up the one start.
    if (!device) {
        why = "no_device";
        return false;
    }
    // A start already running on this thread (Streamline creating objects on the device reaches the mod's layers).
    if (tStarting) {
        why = "reentered";
        return false;
    }
    try {
        // Not held by the queue hook when it asks, so a start from inside WatchDevice's callback cannot wait on itself.
        std::lock_guard lock(gStartMutex);
        const int state = gState.load(std::memory_order_acquire);
        if (state == kStarted) {
            if (device != gDevice) {
                why = "other_device";
                return false;
            }
            // Started for the bridge first and now named as the game's own device: its queues are routed from here.
            if (gameDevice && !gRouteQueues.load(std::memory_order_acquire) && !single_overlay::native::InsideLoader())
                RouteGameQueues(device);
            return true;
        }
        if (state == kFailed) {
            why = gWhy.load(std::memory_order_acquire);
            return false;
        }
        // Loading libraries and slInit do not belong under the loader lock. Nothing was tried: the one start is kept.
        if (single_overlay::native::InsideLoader()) {
            why = "loader_lock";
            return false;
        }
        tStarting = true;
        const HMODULE previousModel = GetModuleHandleW(kFiles[5]);
        const bool started = StartLocked(device, gameDevice);
        if (started && !previousModel) gModelAtStart = GetModuleHandleW(kFiles[5]);
        tStarting = false;
        gState.store(started ? kStarted : kFailed, std::memory_order_release);
        if (started) return true;
        why = gWhy.load(std::memory_order_acquire);
        Log(L"not started: %hs. The seat stays off for this process", why);
        return false;
    } catch (...) {
        tStarting = false;
        why = "exception";
        return false;
    }
}

bool Started() noexcept
{
    return gState.load(std::memory_order_acquire) == kStarted;
}

ID3D12Device* Device() noexcept
{
    return Started() ? gDevice : nullptr;
}

HRESULT CreateQueue(const D3D12_COMMAND_QUEUE_DESC& desc, ID3D12CommandQueue** native) noexcept
{
    if (!native) return E_POINTER;
    *native = nullptr;
    if (!Started()) return E_FAIL;
    return CreateThroughProxy(desc, nullptr, native);
}

IUnknown* CreationQueue(IUnknown* queue) noexcept
{
    if (!queue || !Started()) return queue;
    ID3D12CommandQueue* native = nullptr;
    if (FAILED(queue->QueryInterface(IID_PPV_ARGS(&native))) || !native) return queue;
    // Not referenced for the caller: the proxy lives while the queue the caller holds does.
    ID3D12CommandQueue* const proxy = ProxyOf(native);
    native->Release();
    return proxy ? static_cast<IUnknown*>(proxy) : queue;
}

PresentQueues::PresentQueues(IUnknown* gameQueue) noexcept : outer_(tPresentQueues)
{
    tPresentQueues = this;
    ID3D12CommandQueue* queue = nullptr;
    if (!gameQueue || !Started() || FAILED(gameQueue->QueryInterface(IID_PPV_ARGS(&queue))) || !queue) return;
    ID3D12Device* device = nullptr;
    const bool has = SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))) && device;
    queue->Release();
    if (!has) return;
    // Only a wrapper over the seat's own device.
    Microsoft::WRL::ComPtr<ID3D12Device> native;
    bool hooked = false;
    if (device != gDevice && single_overlay::native::Unwrap(device, native) && native.Get() == gDevice) {
        try {
            hooked = EnsureQueueHooks(gDevice);
        } catch (...) {
        }
    }
    if (hooked) device_ = device;
    else device->Release();
}

PresentQueues::~PresentQueues()
{
    tPresentQueues = outer_;
    for (size_t index = 0; index < count_; ++index) made_[index].wrapped->Release();   // the chain keeps its own
    if (device_) device_->Release();
}

IUnknown* PresentQueues::Wrapped(IUnknown* queue) noexcept
{
    const PresentQueues* const self = tPresentQueues;
    if (!self || !self->count_ || !queue) return queue;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> native;
    if (!single_overlay::native::Unwrap(queue, native) || !native) return queue;
    for (size_t index = 0; index < self->count_; ++index)
        if (self->made_[index].native == native.Get()) return self->made_[index].wrapped;
    return queue;
}

bool PresentQueues::Create(ID3D12Device* device, const D3D12_COMMAND_QUEUE_DESC* desc, ID3D12CommandQueue** native) noexcept
{
    PresentQueues* const self = tPresentQueues;
    if (!self || !self->device_ || self->creating_ || device != gDevice || !desc || desc->Type != D3D12_COMMAND_LIST_TYPE_DIRECT
        || self->count_ == std::size(self->made_))
        return false;
    ID3D12CommandQueue* wrapped = nullptr;
    self->creating_ = true;   // the wrapper calls the hooked body
    const HRESULT created = self->device_->CreateCommandQueue(desc, IID_PPV_ARGS(&wrapped));
    self->creating_ = false;
    if (FAILED(created) || !wrapped) return false;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> behind;
    if (!single_overlay::native::Unwrap(wrapped, behind) || !behind || behind.Get() == wrapped) {
        wrapped->Release();
        return false;
    }
    self->made_[self->count_++] = {behind.Get(), wrapped};
    *native = behind.Detach();
    return true;
}

bool UpgradeFactory(IDXGIFactory2** factory) noexcept
{
    if (!factory || !*factory || !Started()) return false;
    IDXGIFactory2* const native = *factory;
    IDXGIFactory* upgraded = native;
    sl::Result result = sl::Result::eOk;
    IDXGIFactory2* proxy = nullptr;
    {
        // The mod's own hook on slUpgradeInterface wraps an upgraded factory for the menu, except inside an internal
        // scope. This factory is asked for by the menu's layer itself, which wants Streamline's object.
        single_overlay::InternalScope internal;
        result = gApi.upgradeInterface(reinterpret_cast<void**>(&upgraded));
        if (result == sl::Result::eOk && upgraded && upgraded != static_cast<IDXGIFactory*>(native)) {
            // The proxy starts as IDXGIFactory; asking for IDXGIFactory2 also moves it to that revision inside.
            upgraded->QueryInterface(IID_PPV_ARGS(&proxy));
            // slUpgradeInterface's reference. With the one just taken, the proxy is left with exactly one, the
            // caller's; without it (no IDXGIFactory2) this ends the proxy, and with it the reference the proxy added
            // to the factory.
            upgraded->Release();
        }
    }
    if (!proxy) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) Log(L"slUpgradeInterface(factory) gave no IDXGIFactory2 proxy: %hs", ResultName(result));
        return false;
    }
    // The proxy holds a reference of its own on the factory passed in; the caller keeps the one it came with.
    *factory = proxy;
    return true;
}

void ChainCreated(IDXGISwapChain* streamlineChain, uint32_t width, uint32_t height) noexcept
{
    if (!Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        if (frame.on) SetGeneration(frame, false, "chain_created");
        ResetFrames(frame);
        frame.chain = streamlineChain;
        frame.width = width;
        frame.height = height;
        frame.statusLogged = UINT32_MAX;
        Log(L"chain %p is Streamline's, %ux%u", static_cast<void*>(streamlineChain), width, height);
    } catch (...) {}
}

void ChainReleased() noexcept
{
    if (!Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        SetGeneration(frame, false, "chain_released");
        ResetFrames(frame);
        if (frame.chain) Log(L"chain %p let go after %llu tagged frames", static_cast<void*>(frame.chain),
            static_cast<unsigned long long>(gTagged.load(std::memory_order_relaxed)));
        frame.chain = nullptr;
    } catch (...) {}
}

void FirstSubmit() noexcept
{
    if (!gSubmitPending.load(std::memory_order_relaxed) || !Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        MarkSubmit(frame);
    } catch (...) {}
}

void BeforePresent(ID3D12GraphicsCommandList* list, const live::FeedFrame* feed, bool off) noexcept
{
    if (!Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        if (!OpenFrame(frame)) {
            frame.taggedRun = 0;
            SetGeneration(frame, false, "no_frame_token");
            return;
        }

        const bool inputs = feed && feed->depth && feed->motion && feed->width && feed->height;
        // The constants and the tags are out already when Evaluate ran for this frame, with these values.
        if (!frame.constantsSet) {
            // The game's convention when the feed knows it, else standard depth (0 near, 1 far).
            if (inputs) frame.inverted = feed->reversedKnown && feed->reversed;
            frame.jitterX = inputs ? feed->jitterX : 0.0f;
            frame.jitterY = inputs ? feed->jitterY : 0.0f;
            frame.reset = inputs && feed->reset;
            TakeCamera(frame, inputs ? feed : nullptr);
        }
        SetConstants(frame, inputs ? feed->width : frame.width, inputs ? feed->height : frame.height);
        bool tagged = false;
        // Composed against an image stored upside down (a Unity render texture at the scene event): DLSS read those
        // with it, the generator reads the copies that lie as the presented frames do. They replace the frame's
        // depth and vector tags here, after DLSS's evaluation was recorded with the others.
        const bool turned = inputs && feed->screenDepth && feed->screenMotion && list;
        if (frame.constantsSet && turned) {
            live::FeedFrame screen = *feed;
            screen.depth = feed->screenDepth;
            screen.motion = feed->screenMotion;
            tagged = Tag(frame, list, screen);
        } else if (frame.constantsSet && inputs) {
            // Evaluate sent depth and motion only. A later game-FG call can add the interface for this present.
            tagged = (frame.tagged && !feed->hudless && !feed->ui) || Tag(frame, list, *feed);
        }
        if (!tagged && (frame.tagsSet || frame.tagged)) ClearTags(frame);
        frame.tagsSet = tagged;
        if (!tagged) frame.taggedRun = 0;
        else {
            if (frame.taggedRun < kFramesBeforeOn) ++frame.taggedRun;
            gTagged.fetch_add(1, std::memory_order_relaxed);
        }
        const bool on = tagged && frame.taggedRun >= kFramesBeforeOn;
        SetGeneration(frame, on, on ? "tagged_frames" : off ? "switched_off" : inputs ? "tags_refused_or_too_few" : "no_inputs", !off);

        AnswerPing(frame);
        Marker(frame, sl::PCLMarker::eRenderSubmitEnd, "slPCLSetMarker(eRenderSubmitEnd)");
        Marker(frame, sl::PCLMarker::ePresentStart, "slPCLSetMarker(ePresentStart)");
        gPing.FrameClosed();
        frame.presentOpen = true;
    } catch (...) {}
}

void SubmissionFailed() noexcept
{
    if (!Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        if (frame.token && (frame.tagged || frame.tagsSet)) ClearTags(frame);
        frame.tagged = frame.tagsSet = false;
        frame.taggedRun = 0;
        SetGeneration(frame, false, "submission_failed");
    } catch (...) {}
}

void AfterPresent(HRESULT result) noexcept
{
    if (!Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        // A present the seat did not open (the feed attached in the middle of it) is not a frame of its own.
        if (!frame.presentOpen) return;
        Marker(frame, sl::PCLMarker::ePresentEnd, "slPCLSetMarker(ePresentEnd)");
        frame.presentOpen = false;
        if (FAILED(result) && result != frame.presentError) {
            frame.presentError = result;
            Log(L"present returned 0x%08X", unsigned(result));
        }
        if (result == S_OK) PollState(frame);
        else frame.taggedRun = 0;
        BeginFrame(frame, true);
    } catch (...) {}
}

void Resizing() noexcept
{
    if (!Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        // Off before the buffers or the fullscreen state change; back on once eight tagged frames followed.
        SetGeneration(frame, false, "resize");
        if (frame.token && (frame.tagged || frame.tagsSet)) ClearTags(frame);
        ResetFrames(frame);
    } catch (...) {}
}

void Resized(uint32_t width, uint32_t height) noexcept
{
    if (!Started()) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        if (width && height) {
            frame.width = width;
            frame.height = height;
        }
        frame.taggedRun = 0;
    } catch (...) {}
}

bool DlssAvailable(const char*& why) noexcept
{
    why = "";
    const int state = gState.load(std::memory_order_acquire);
    if (state == kIdle) {
        const char* seat = "";
        if (!Available(seat)) {
            why = seat;
            return false;
        }
        const driver_cache::Plan plan = ThePlan();
        if (plan.dlss) return true;
        // alpha.43: no DLSS model anywhere: NVIDIA's updater fetches it, and `why` follows it.
        if (plan.downloadDlss) { why = driver_cache::DlssDownloadReason(DlssDownloadStep()); return false; }
        if (plan.driverPlugins) { why = "dlss_not_downloaded"; return false; }
        return DlssFilesPresent(why);
    }
    if (state == kFailed) {
        why = gWhy.load(std::memory_order_acquire);
        return false;
    }
    if (gDlssReady.load(std::memory_order_acquire)) return true;
    why = gDlssWhy.load(std::memory_order_acquire);
    return false;
}

live_policy::RenderRange RenderLimits(live_policy::DlssQuality quality, uint32_t width, uint32_t height, bool hdr) noexcept
{
    if (!Started() || !gDlssReady.load(std::memory_order_acquire) || !width || !height) return {};
    try {
        std::lock_guard lock(gFrame.mutex);
        if (!gApi.dlssGetOptimalSettings) return {};
        sl::DLSSOptions options{};
        options.mode = DlssModeOf(quality);
        if (options.mode == sl::DLSSMode::eOff) return {};
        options.outputWidth = width;
        options.outputHeight = height;
        options.colorBuffersHDR = hdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        options.useAutoExposure = sl::Boolean::eTrue;
        sl::DLSSOptimalSettings optimal{};
        if (gApi.dlssGetOptimalSettings(options, optimal) != sl::Result::eOk) return {};
        return {optimal.renderWidthMin, optimal.renderHeightMin, optimal.renderWidthMax, optimal.renderHeightMax};
    } catch (...) { return {}; }
}

void ResendDlssOptions() noexcept { gDlssResend.store(true, std::memory_order_release); }

bool Evaluate(ID3D12GraphicsCommandList* list, const live::FeedFrame& feed, const Upscale& upscale) noexcept
{
    if (!Started() || !gDlssReady.load(std::memory_order_acquire)) return false;
    if (!list || !feed.depth || !feed.motion || !feed.width || !feed.height || !upscale.color || !upscale.output
        || !upscale.renderWidth || !upscale.renderHeight || !upscale.outputWidth || !upscale.outputHeight)
        return false;
    const sl::DLSSMode mode = DlssModeOf(upscale.quality);
    if (mode == sl::DLSSMode::eOff) return false;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        if (!OpenFrame(frame)) return false;
        // The frame's constants, once: BeforePresent, which follows, finds them sent.
        if (!frame.constantsSet) {
            frame.inverted = feed.reversedKnown && feed.reversed;
            frame.jitterX = feed.jitterX;
            frame.jitterY = feed.jitterY;
            frame.reset = feed.reset;
            TakeCamera(frame, &feed);
            SetConstants(frame, feed.width, feed.height);
        }
        bool done = frame.constantsSet && SetDlssOptions(frame, upscale, mode);
        if (done) {
            sl::Extent scene{};
            scene.width = feed.width;
            scene.height = feed.height;
            sl::Extent input{};
            input.left = upscale.colorLeft;
            input.top = upscale.colorTop;
            input.width = upscale.renderWidth;
            input.height = upscale.renderHeight;
            sl::Extent target{};
            target.width = upscale.outputWidth;
            target.height = upscale.outputHeight;
            const uint32_t read = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            sl::Resource depth(sl::ResourceType::eTex2d, feed.depth, read);
            sl::Resource motion(sl::ResourceType::eTex2d, feed.motion, read);
            sl::Resource color(sl::ResourceType::eTex2d, upscale.color, upscale.colorState);
            sl::Resource output(sl::ResourceType::eTex2d, upscale.output, uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            depth.flags = motion.flags = color.flags = output.flags = 0;   // the one member the type leaves unset
            // Depth and vectors stay as they are until the present (DLSS-G reads the same tags there); the image and
            // the output only have to hold until the evaluation below.
            sl::ResourceTag tags[4] = {
                sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &scene),
                sl::ResourceTag(&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &scene),
                sl::ResourceTag(&color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &input),
                sl::ResourceTag(&output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &target),
            };
            sl::Result result = gApi.setTagForFrame(*frame.token, Viewport(), tags, 4, list);
            Note("slSetTagForFrame(dlss)", result);
            if (result == sl::Result::eOk) {
                frame.tagged = true;
                const sl::ViewportHandle viewport = Viewport();
                const sl::BaseStructure* inputs[] = { &viewport };
                result = gApi.evaluateFeature(sl::kFeatureDLSS, *frame.token, inputs, 1, list);
                Note("slEvaluateFeature(dlss)", result);
                // Streamline answers eWarnOutOfVRAM only once the evaluation itself succeeded (sl.common's
                // slEvaluateFeatureInternal looks at the VRAM budget after the plugin returned eOk): DLSS's image was
                // written. Taken as a failure, DLSS started over every few frames and was then refused for the
                // session (XCOM 2 at 4K with DLSS-G, gameinputs.7, 6 Dec: the picture flickered between DLSS and not).
                done = result == sl::Result::eOk || result == sl::Result::eWarnOutOfVRAM;
                if (result == sl::Result::eWarnOutOfVRAM) gDlssOutOfVram.fetch_add(1, std::memory_order_relaxed);
            } else
                done = false;
        }
        if (!done) {
            gDlssFailures.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (gDlssEvaluated.fetch_add(1, std::memory_order_relaxed) == 0) Log(L"DLSS evaluated its first frame");
        return true;
    } catch (...) {
        return false;
    }
}

void ReleaseDlss() noexcept
{
    if (!Started() || !gDlssReady.load(std::memory_order_acquire)) return;
    try {
        Frame& frame = gFrame;
        std::lock_guard lock(frame.mutex);
        if (frame.dlssMode == UINT32_MAX) return;
        sl::DLSSOptions options{};
        options.mode = sl::DLSSMode::eOff;
        Note("slDLSSSetOptions(off)", gApi.dlssSetOptions(Viewport(), options));
        if (gApi.freeResources) Note("slFreeResources(dlss)", gApi.freeResources(sl::kFeatureDLSS, Viewport()));
        frame.dlssMode = UINT32_MAX;
        Log(L"DLSS released after %llu evaluations", static_cast<unsigned long long>(gDlssEvaluated.load(std::memory_order_relaxed)));
    } catch (...) {}
}

Status Snapshot() noexcept
{
    Status status;
    const int state = gState.load(std::memory_order_acquire);
    status.started = state == kStarted;
    status.supported = gSupported.load(std::memory_order_relaxed);
    status.on = gOn.load(std::memory_order_relaxed);
    status.statusBits = gStatusBits.load(std::memory_order_relaxed);
    status.presented = gPresented.load(std::memory_order_relaxed);
    status.maxGenerated = gMaxGenerated.load(std::memory_order_relaxed);
    status.tagged = gTagged.load(std::memory_order_relaxed);
    status.why = state == kFailed ? gWhy.load(std::memory_order_acquire) : "";
    status.dlssReady = gDlssReady.load(std::memory_order_acquire);
    status.dlssWhy = status.dlssReady ? "" : gDlssWhy.load(std::memory_order_acquire);
    // alpha.43: a seat that started while NVIDIA's updater fetched the DLSS model follows the download.
    if (!status.dlssReady && status.dlssWhy && !strcmp(status.dlssWhy, "dlss_downloading"))
        status.dlssWhy = driver_cache::DlssDownloadReason(DlssDownloadStep());
    status.dlssEvaluated = gDlssEvaluated.load(std::memory_order_relaxed);
    status.dlssFailures = gDlssFailures.load(std::memory_order_relaxed);
    status.dlssOutOfVram = gDlssOutOfVram.load(std::memory_order_relaxed);
    status.cameraFitted = gCameraFitted.load(std::memory_order_relaxed);
    status.cameraStill = gCameraStill.load(std::memory_order_relaxed);
    status.cameraRefused = gCameraRefused.load(std::memory_order_relaxed);
    status.cameraAges = gCameraAges.load(std::memory_order_relaxed);
    status.lensFovDegrees = gLensFovDegrees.load(std::memory_order_relaxed);
    status.lensEstimateDegrees = gLensEstimateDegrees.load(std::memory_order_relaxed);
    status.lensSource = gLensSource.load(std::memory_order_relaxed);
    status.lensTurns = gLensTurns.load(std::memory_order_relaxed);
    status.poseSteps = gPoseSteps.load(std::memory_order_relaxed);
    for (int i = 0; i < 3; ++i) {
        status.posePosition[i] = gPosePosition[i].load(std::memory_order_relaxed);
        status.poseForward[i] = gPoseForward[i].load(std::memory_order_relaxed);
    }
    return status;
}
}
