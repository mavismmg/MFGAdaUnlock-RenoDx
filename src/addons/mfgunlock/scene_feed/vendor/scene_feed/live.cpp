// SceneFeed live: the feed itself (live.h). It decides whether the feed runs in this process, which seat takes the
// game's chain, and each frame moves an observer's capture through the composer to that seat.
//
// One chain is fed per process. Everything per frame happens on the presenting thread, inside the menu proxy's
// Present, on one command list of the feed's own that is executed on the presenting queue before the frame is
// presented. Anything that is not established leaves the frame as the game presented it.
#include "../../feed_host.hpp"
#include "scene_feed/live.h"
#include "d3d12_fence.h"
#include "scene_feed/camera_matrix.h"
#include "scene_feed/creation_policy.h"
#include "scene_feed/creation_screen.h"
#include "scene_feed/census_common.h"
#include "scene_feed/cost.h"
#include "scene_feed/discovery.h"
#include "scene_feed/engine_motion.h"
#include "scene_feed/game_clock.h"
#include "scene_feed/game_files.h"
#include "scene_feed/layer_view.h"
#include "scene_feed/layer_probe.h"
#include "scene_feed/live_bridge.h"
#include "scene_feed/live_compose.h"
#include "scene_feed/live_d3d11.h"
#include "scene_feed/live_d3d12.h"
#include "scene_feed/live_opti.h"
#include "scene_feed/opti_ngx.h"
#include "scene_feed/seat_dlssg.h"
#include "scene_feed/unity_screen.h"
#include "scene_feed/fromsoft_policy.h"
#include "scene_feed/fromsoft_screen.h"
#include "scene_feed/ue3_screen.h"
#include "scene_feed/unreal_cvars.h"
#include "scene_feed/vulkan_front.h"
#include "scene_feed/vulkan_game_inputs.h"
#include "scene_feed/vulkan_observer.h"
#include "dxvk_module.h"
#include "latency_probe.h"
#include "optiscaler_host.h"
#include "optiscaler_plugin.h"
#include "overlay_graphics_api.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "single_module.h"
#include "ui_host.h"
#include "game_inputs/game_inputs.h"
#if MFG_UNLOCK_XESS
#include "xess/d3d12_host.h"
#endif
#include <d3d11.h>
#include <d3d12.h>
#include "scene_feed_dxbc/show.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <utility>

namespace scene_feed::live
{
using Microsoft::WRL::ComPtr;
using live_policy::Seat;

namespace
{
constexpr uint32_t kLists = 8;                 // command allocators in rotation (a frame may take two: scene event, present)
static_assert(kLists <= layers::Detector::kSlots);
static_assert(kLists <= layer_view::kSlots, "the layer view keeps one descriptor block per recording slot");
constexpr uint32_t kYieldFrames = 240;         // this many frames owned by another source: the feed stands down
constexpr uint64_t kTraceMs = 5000;
constexpr uint64_t kDiscoveryMs = 1000;        // discovery.1: how often the feed's facts go to the report
constexpr DWORD kDrainMs = 1000;
constexpr uint64_t kSwitchesMs = 1000;         // how often the settings file is looked at for the live switches
constexpr uint32_t kDlssRefusals = 3;          // DLSS frames that failed in a row before it stays off for the chain
constexpr uint32_t kDlssLogLines = 96;         // state changes logged per chain
// floor.1: how often a Unity game's main camera is looked at again (a scene change brings another), and how soon
// while the last look found none or could not switch its motion vectors on.
constexpr uint64_t kUnityCameraMs = 5000, kUnityCameraRetryMs = 2000;
// V1.8 game inputs: frames after the last call of the game's that the feed still treats the game as one that hands its
// inputs over (no observer effects, no DLSS on the finished frame, no resolution asks), and the identity its captures
// carry (with the runtime in the low bits) so a change of runtime restarts the audit.
constexpr uint64_t kGameRecentFrames = 120;
using live_policy::kGameKey;

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[900]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

// ---------------------------------------------------------------- settings
live_policy::Settings ReadSettings() noexcept
{
    live_policy::Settings settings;
    try {
        const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
        if (path.empty()) return settings;
        enum class Setting { eOn, eOff, eInvalid, eMissing };
        const auto flag = [&](const wchar_t* key, bool missing) {
            const Setting value = standalone_ui::ReadOnOff(L"SceneFeed", key, path.c_str(), Setting::eMissing);
            return value == Setting::eOn ? true : value == Setting::eOff ? false : missing;
        };
        const auto text = [&](const wchar_t* key, wchar_t* value, DWORD count) {
            GetPrivateProfileStringW(L"SceneFeed", key, L"", value, count, path.c_str());
        };
        settings.enabled = flag(L"Enabled", settings.enabled) && mfgunlock::scenefeed::callbacks().wanted
            && mfgunlock::scenefeed::callbacks().wanted();   // MFG Unlock: "Add frame generation"
        settings.bridgeD3D11 = flag(L"BridgeD3D11", settings.bridgeD3D11);
        settings.bridgeVulkan = flag(L"BridgeVulkan", settings.bridgeVulkan);
        settings.observeVulkan = flag(L"ObserveVulkan", settings.observeVulkan);
        settings.takeD3D12 = flag(L"D3D12", settings.takeD3D12);
        settings.force = flag(L"Force", settings.force);
        settings.optiUpscaleOnly = flag(L"OptiUpscaleOnly", false);
        settings.trace = flag(L"Trace", settings.trace);
        settings.discovery = flag(L"Discovery", settings.discovery);
        settings.dlss = flag(L"Dlss", settings.dlss);
        settings.jitter = flag(L"Jitter", settings.jitter);
        settings.jitterFlipX = flag(L"JitterFlipX", settings.jitterFlipX);
        settings.jitterFlipY = flag(L"JitterFlipY", settings.jitterFlipY);
        settings.gameMotionBlur = flag(L"GameMotionBlur", settings.gameMotionBlur);
        settings.gameTaa = flag(L"GameTaa", settings.gameTaa);
        settings.gameSpeed = flag(L"GameSpeed", settings.gameSpeed);
        settings.gameJitterFlipX = flag(L"GameJitterFlipX", settings.gameJitterFlipX);
        settings.gameJitterFlipY = flag(L"GameJitterFlipY", settings.gameJitterFlipY);
        settings.cameraFill = flag(L"CameraFill", settings.cameraFill);
        settings.carriedLight = flag(L"CarriedLight", settings.carriedLight);
        settings.generatorCamera = flag(L"GeneratorCamera", settings.generatorCamera);
        settings.unrealView = flag(L"UnrealView", settings.unrealView);
        settings.cameraRead = flag(L"CameraRead", flag(L"UnityView", settings.cameraRead));
        settings.hdr10 = flag(L"Hdr10", settings.hdr10);
        settings.emulateFullscreen = flag(L"FullscreenEmulation", settings.emulateFullscreen);
        settings.scaleOutput = flag(L"ScaleOutput", settings.scaleOutput);
        settings.generatorPose = flag(L"GeneratorPose", settings.generatorPose);
        settings.pictureOnly = flag(L"PictureOnly", settings.pictureOnly);
        settings.pictureCamera = flag(L"PictureCamera", settings.pictureCamera);
        settings.pictureLayers = flag(L"PictureLayers", settings.pictureLayers);
        settings.depthContents = flag(L"DepthContents", settings.depthContents);
        settings.interfaceStands = flag(L"InterfaceStands", settings.interfaceStands);
        settings.unityVectors = flag(L"UnityVectors", settings.unityVectors);
        settings.unityNativeCanvas = flag(L"UnityNativeCanvas", settings.unityNativeCanvas);
        settings.ignoreDepth = flag(L"IgnoreDepth", settings.ignoreDepth);
        settings.ignoreVelocity = flag(L"IgnoreVelocity", settings.ignoreVelocity);
        settings.gameInputs = flag(L"GameInputs", settings.gameInputs);
        settings.gameFgTakeover = flag(L"GameFgTakeover", settings.gameFgTakeover);
        settings.gameDlss = flag(L"GameDlss", settings.gameDlss);
        settings.gameCamera = flag(L"GameInputCamera", settings.gameCamera);
        wchar_t value[32]{};
        text(L"GameInputUpsideDown", value, DWORD(std::size(value)));
        if (value[0]) settings.gameUpsideDown = live_policy::ParseFlip(value);
        text(L"DlssMotion", value, DWORD(std::size(value)));
        if (value[0]) settings.dlssAnyMotion = !_wcsicmp(value, L"any");
        settings.dlssCameraMotion = flag(L"DlssCameraMotion", settings.dlssCameraMotion);
        settings.frameGeneration = flag(L"FrameGeneration", settings.frameGeneration);
        text(L"Generator", value, DWORD(std::size(value)));
        if (value[0]) settings.generator = live_policy::ParseGenerator(value);
        text(L"Motion", value, DWORD(std::size(value)));
        if (value[0]) settings.motion = live_policy::ParseMotion(value);
        text(L"Depth", value, DWORD(std::size(value)));
        if (value[0]) settings.depth = live_policy::ParseDepth(value);
        text(L"Flip", value, DWORD(std::size(value)));
        if (value[0]) settings.flip = live_policy::ParseFlip(value);
        text(L"DlssMode", value, DWORD(std::size(value)));
        if (value[0]) settings.dlssMode = live_policy::ParseFeedDlssMode(value);
        settings.namedDlssMode = live_policy::ParseDlssMode(value);
        text(L"OptiDlssMode", value, DWORD(std::size(value)));
        if (value[0]) settings.optiDlssMode = live_policy::ParseDlssMode(value);
        text(L"CameraMotion", value, DWORD(std::size(value)));
        if (value[0]) settings.cameraMotion = live_policy::ParseCameraMotion(value);
        // layerview.1: the layer view, its opacity, and the HUD-less image it gives the DLSS-G seat.
        text(L"LayerView", value, DWORD(std::size(value)));
        if (value[0]) settings.layerView = live_policy::ParseLayerView(value);
        settings.layerViewOpacity = live_policy::LayerViewOpacity(int(GetPrivateProfileIntW(L"SceneFeed", L"LayerViewOpacity",
            int(live_policy::kLayerViewOpacityMax), path.c_str())));
        settings.layerViewHudless = flag(L"LayerViewHudless", settings.layerViewHudless);
        text(L"GeneratorFov", value, DWORD(std::size(value)));
        if (value[0]) settings.generatorFov = live_policy::ParseGeneratorFov(value);
        // mipbias.1: the texture mip bias while the feed's DLSS upscales.
        text(L"MipBias", value, DWORD(std::size(value)));
        if (value[0]) settings.mipBias = mip_bias::ParseSetting(value);
    } catch (...) {}
    return settings;
}

// ---------------------------------------------------------------- does the game bring inputs of its own?
// Upscaler and frame generation runtimes a game loads. A game that has one is served by the existing routes (its
// upscaler's depth and motion vectors are better than anything recovered), and a private Streamline beside a game's
// own would take the place of the game's in the mod's hooks. NVIDIA's frame generation model is no such sign by itself
// (strayfg.1, game_files.h).
constexpr const wchar_t* kInputModules[] = {
    L"sl.interposer.dll", L"nvngx_dlss.dll", L"libxess.dll", L"amd_fidelityfx_dx12.dll",
    L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_upscaler_dx12.dll", L"amd_fidelityfx_vk.dll",
    L"ffx_fsr2_api_x64.dll", L"ffx_fsr2_api_dx12_x64.dll", L"ffx_fsr3upscaler_x64.dll", L"ffx_fsr3_x64.dll",
};

// Whether a runtime of the list keeps the feed out. The game's own Streamline always does: the existing routes serve its
// DLSS Frame Generation, and a private Streamline beside it would take its place in the mod's hooks. The upscalers and
// frame generators do only with [SceneFeed] GameInputs off: V1.8 reads their calls (game_inputs/game_inputs.h), which
// hand over better depth and vectors than anything recovered.
bool Refusing(const wchar_t* name) noexcept
{
    return !_wcsicmp(name, L"sl.interposer.dll") || !Config().gameInputs;
}

std::wstring ExecutablePath()
{
    wchar_t path[2048]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
    return length && length < std::size(path) ? std::wstring(path, length) : std::wstring{};
}

// Whether the game asks NGX for frame generation without Streamline. Not read under the loader lock: it may then.
bool GameAsksForFrames(const std::wstring& root)
{
    if (single_overlay::native::InsideLoader()) return true;
    static std::mutex mutex;
    static std::vector<HMODULE> checked;
    std::lock_guard lock(mutex);
    return game_files::GameAsksForFrames(root, single_module::Self(), checked);
}

// A runtime of the game's that is loaded right now and keeps the feed out (the private Streamline's own modules do not
// count).
const wchar_t* InputModuleLoaded() noexcept
{
    for (const wchar_t* name : kInputModules) {
        if (!Refusing(name)) continue;
        const HMODULE module = GetModuleHandleW(name);
        if (module && !seat_dlssg::OwnsRuntime(module, name)) return name;
    }
    // NGX loads the model it finds beside the game, or the driver's own, for a game that only upscales with DLSS too.
    const HMODULE model = GetModuleHandleW(game_files::kModel);
    if (!model || seat_dlssg::OwnsRuntime(model, game_files::kModel)) return nullptr;
    try {
        if (!GameAsksForFrames(game_files::Root(ExecutablePath()))) return nullptr;
    } catch (...) {}
    return game_files::kModel;
}

// The first file beside the game that keeps the feed out, or "". only: one runtime of the list, whatever GameInputs says
// of it.
std::wstring InputFileOnDisk(const wchar_t* only = nullptr)
{
    const std::wstring executable = ExecutablePath();
    const std::wstring root = game_files::Root(executable);
    if (root.empty()) return {};
    game_files::Search search{executable.c_str(), seat_dlssg::Folder()};
    if (only) search.names.push_back(only);
    else {
        for (const wchar_t* name : kInputModules)
            if (Refusing(name)) search.names.push_back(name);
    }
    game_files::SearchFolder(root, game_files::kGameDepth, search);
    if (only || !search.found.empty() || search.model.empty()) return search.found;
    // The model without Streamline beside it. An Unreal game may keep Streamline with the engine's plug-ins.
    if (const std::wstring engine = game_files::EngineBeside(root); !engine.empty())
        game_files::SearchFolder(engine, game_files::kEngineDepth, search);
    if (!search.found.empty()) return search.found;
    if (search.plugin || !search.Complete() || GameAsksForFrames(root)) return search.model;
    Log(L"%ls is not the game's: no Streamline beside the game, and none of its modules asks NGX for frame generation. It does "
        L"not keep the feed out", search.model.c_str());
    return {};
}

// opti: paired FG callbacks. independent: our present observer and the host's public NGX input.
// file: with game_inputs_on_disk, the file as the player finds it from the game's folder.
struct Gate
{
    bool wanted = false; bool opti = false; bool independent = false; const char* refusal = "not_decided"; std::string file;
};
std::atomic<bool> gOptiReady{false};

live_policy::OptiRoute OptiRouteNow() noexcept
{
    const bool ready = gOptiReady.load(std::memory_order_acquire);
    const bool registered = live_opti::Registered();
    const bool plugin = optiscaler_host::CurrentRoute() == optiscaler_host::Route::Plugin;
    const bool selected = plugin && registered && optiscaler_host::PluginFgInputSelected(live_opti::kNameW);
    const bool ask = plugin && ready && !selected && Config().optiUpscaleOnly;
    const bool plain = ask && live_policy::PlainOptiPresentation(optiscaler_host::ReadFrameGenSetting(L"FGInput").c_str(),
        optiscaler_host::ReadFrameGenSetting(L"FGOutput").c_str());
    return live_policy::ChooseOptiRoute(plugin, ready, registered, selected, ask, plain, plain && opti_ngx::Available());
}

Gate DecideGate() noexcept
{
    Gate gate;
    const auto& settings = Config();
    try {
        std::wstring detail;
        // OptiScaler ships the same upscaler and frame generation runtimes the game-inputs checks look for, usually
        // beside the game: on its route the player's choice of the input (FGInput=Plugin) stands in for those checks.
        const bool opti = optiscaler_host::Detected();
        const auto route = opti ? OptiRouteNow() : live_policy::OptiRoute{};
        if (!settings.enabled) gate.refusal = "switched_off";
        else if (census::Enabled()) gate.refusal = "census";
        else if (*route.refusal) gate.refusal = route.refusal;
        else if (census::AntiCheatRunning(detail)) gate.refusal = "anti_cheat";
        else if (const wchar_t* loaded = opti || settings.force ? nullptr : InputModuleLoaded()) {
            gate.refusal = "game_inputs_loaded";
            detail = loaded;
        }
        else if (!opti && !settings.force && !(detail = InputFileOnDisk()).empty()) {
            gate.refusal = "game_inputs_on_disk";
            gate.file = game_files::ShownPath(detail, game_files::Root(ExecutablePath()));
        }
        else { gate.wanted = true; gate.independent = route.independent; gate.opti = opti && !route.independent; gate.refusal = ""; }
        Log(L"feed %s for this process: reason=%hs%s%s route=%hs (generator=%u motion=%u depth=%u bridge=%d d3d12=%d force=%d)",
            gate.wanted ? L"available" : L"off", gate.wanted ? "-" : gate.refusal, detail.empty() ? L"" : L" ", detail.c_str(),
            route.independent ? "optiscaler_ngx" : opti ? "optiscaler_fg_input" : "own", unsigned(settings.generator), unsigned(settings.motion),
            unsigned(settings.depth), settings.bridgeD3D11, settings.takeD3D12, settings.force);
        // discovery.1: the game card (engine, way in, modules) is written once a process, feed or no feed.
        if (settings.discovery) discovery::OnGate(gate.wanted, gate.refusal, detail.empty() ? nullptr : detail.c_str());
    } catch (...) { gate.wanted = false; gate.opti = false; gate.refusal = "exception"; }
    return gate;
}

const Gate& TheGate() noexcept
{
    static const Gate gate = DecideGate();
    static const bool pending = live_policy::PendingOptiRegistration(gate.refusal);
    if (!pending || !gOptiReady.load(std::memory_order_acquire) || optiscaler_host::CurrentRoute() != optiscaler_host::Route::Plugin) return gate;
    // Registration publishes only an atomic flag under the loader lock. The
    // first ordinary caller afterwards reruns every check, including the INI
    // and anti-cheat checks. Existing references stay valid across the change.
    static const Gate registered = DecideGate();
    return registered;
}

// ---------------------------------------------------------------- seats
bool XemfgOn() noexcept
{
#if MFG_UNLOCK_XESS
    return xess_d3d12::Enabled();
#else
    return false;
#endif
}

// The player's XeMFG standalone switch is an explicit ask for XeMFG; otherwise DLSS-G where it can run. `behind`
// (xemfgseat.1): XeFG is prepared to be the DLSS-G seat's generator behind the private Streamline.
live_policy::SeatChoice Choose(bool dlssgReady, bool behind = false) noexcept
{
    live_policy::SeatInputs inputs;
    inputs.wanted = Config().generator;
    if (inputs.wanted == live_policy::Generator::eAuto && XemfgOn()) inputs.wanted = live_policy::Generator::eXemfg;
    inputs.dlssgReady = dlssgReady;
    inputs.xemfgReady = XemfgOn();
    inputs.xemfgBehindDlssg = behind;
    return live_policy::ChooseSeat(inputs);
}

bool DlssgAsked() noexcept
{
    // OptiScaler's route: its own Streamline, never a second one of ours.
    if (opti::Route() || OptiUpscaleOnly()) return false;
    const auto generator = Config().generator;
    return generator == live_policy::Generator::eDlssg || (generator == live_policy::Generator::eAuto && !XemfgOn());
}

// xemfgseat.1: the menu's XeMFG switch asks for XeMFG (not [SceneFeed] Generator=xemfg, which keeps the XeMFG host's own
// swap chain), and XeFG could run behind the private Streamline on the GPU of `device` (the game's: the device of its
// first DIRECT queue, or of its swap chain). The DLSS-G seat then starts with XeFG as its generator: Streamline keeps
// the swap chain, so exclusive fullscreen and HDR stay as the game asks, and the switch changes the generator live
// (patcher.cpp's generator swap), as in a game with Streamline of its own.
bool XemfgBehindDlssg(ID3D12Device* device) noexcept
{
#if MFG_UNLOCK_XESS
    return device && Config().generator == live_policy::Generator::eAuto && XemfgOn()
        && xess_d3d12::RouteFitsBehindStreamline(device);
#else
    (void)device;
    return false;
#endif
}

// The private Streamline is wanted on `device`: for DLSS-G, or for XeFG behind it.
bool DlssgAskedFor(ID3D12Device* device) noexcept
{
    return DlssgAsked() || XemfgBehindDlssg(device);
}

// Whether `luid` is an NVIDIA adapter, asked of the system's DXGI beneath the mod's own layers.
bool NvidiaAdapter(const LUID& luid) noexcept
{
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const HMODULE dxgi = single_module::LoadSystemModule(L"dxgi.dll");
    const auto create = dxgi ? reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    if (!create) return false;
    single_overlay::InternalScope internal;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(create(IID_PPV_ARGS(&factory))) || !factory) return false;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT index = 0; factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf()) == S_OK; ++index) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.AdapterLuid.LowPart == luid.LowPart
            && desc.AdapterLuid.HighPart == luid.HighPart)
            return desc.VendorId == 0x10DE;
    }
    return false;
}

std::atomic<bool> gDlssgStartTried{false};
// Why the game's chain has no generator, for the menu's "Waiting for a frame generator" row. Static strings only.
std::atomic<const char*> gNoSeatWhy{""};

// Starts the private Streamline on a game's device, once. `early`: from the device gateway, before the game made
// its queues (they are then created through Streamline's device proxy).
bool StartDlssg(ID3D12Device* device, bool early) noexcept
{
    if (seat_dlssg::Started()) return seat_dlssg::Device() == device;
    if (gDlssgStartTried.exchange(true)) return false;
    const char* why = "";
    bool started = false;
    if (!seat_dlssg::Available(why)) {}
    else if (const wchar_t* module = InputModuleLoaded(); module && !Config().force) {
        // Nothing was tried, and a bridge does not ask this: the driver's NGX loads its own nvngx_dlssg.dll beside a
        // game's DLSS.
        why = "game_inputs_loaded";
        gDlssgStartTried = false;
    }
    else if (!NvidiaAdapter(device->GetAdapterLuid())) { why = "not_nvidia"; gDlssgStartTried = false; }   // another device may follow
    else {
        started = seat_dlssg::Start(device, true, why);
        // A refusal that tried nothing (the loader lock, a start already running on this thread) keeps the one start.
        if (!started && !seat_dlssg::Started() && why && (!strcmp(why, "loader_lock") || !strcmp(why, "reentered")))
            gDlssgStartTried = false;
    }
    Log(L"DLSS-G seat %s on the game's device (%hs): %hs", started ? L"started" : L"not started",
        early ? "before its queues" : "at swap chain creation", started ? "ok" : why);
    gNoSeatWhy = started ? "" : why;
    return started;
}

// seat_dlssg::WatchDevice's call: a watched device is about to create its first DIRECT command queue, so it is the
// device the game renders with.
void OnFirstQueue(ID3D12Device* device) noexcept
{
    try {
        // V1.8.1: a Vulkan game's DirectX 12 device is one it keeps on the side (Enshrouded makes one before its swap
        // chain). Its picture goes through the Vulkan front, whose own device the private Streamline starts on.
        if (device && vulkan_front::DeviceReady()) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) Log(L"a DirectX 12 device of this Vulkan game: the DLSS-G seat waits for the Vulkan chain");
            return;
        }
        if (device && DlssgAskedFor(device)) StartDlssg(device, true);
    } catch (...) {}
}

thread_local Seat tBridgeSeat = Seat::eNone;   // the presentation chain a bridge is creating on this thread
std::atomic<bool> gBridgedOnce{false};

// ---------------------------------------------------------------- the feed
struct DlssOutcome
{
    live_policy::DlssStep step;
    uint32_t renderWidth = 0, renderHeight = 0, outputWidth = 0, outputHeight = 0;
    bool evaluated = false;
    live_policy::DlssMotion motion = live_policy::DlssMotion::eNone;   // what its vectors were (gameinputs.6)
};

// A frame's capture, composition and DLSS: made inside its present, or before it at the scene event (SceneDoneLocked,
// bridge::SceneEvent), and then used by the present.
struct Prepared
{
    bool valid = false;
    uint64_t number = 0;                 // the feed.frame it belongs to
    bool scene = false;                  // made at the scene event: DLSS read the camera's image, the scene alone
    // Made at a DirectX 12 game's anti-aliasing pass (d3d12taa.1, live12 TaaPass), on the game's own list: DLSS's
    // image went into the pass's output there.
    bool taa12 = false;
    // V1.8: made at a call of the game's to its upscaler (game_inputs.h), on the game's own list: DLSS's image, if it ran,
    // went into the call's output there, in the game's upscaler's place.
    bool game = false;
    SceneCapture capture{};
    live_policy::FeedDecision decision{};
    FeedFrame frame{};
    bool composed = false;
    bool holdOptiDepth = false;
    DlssOutcome dlss{};
};

struct Feed
{
    std::recursive_mutex mutex;
    // The menu's proxy owns the chain and detaches the feed before it lets go. No reference is held here: the
    // proxy's live XeMFG move needs the chain's last reference to be its own.
    IDXGISwapChain* chain = nullptr;
    IDXGISwapChain3* chain3 = nullptr;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Device> device;
    Seat seat = Seat::eNone;
    bool bridged = false;
    // V1.8.1: bridged from a Vulkan game (vulkan_front.h). Its depth and vectors are its own upscaler's inputs or none, so
    // nothing is asked of its engine and the feed's DLSS does not run.
    bool vulkan = false;
    // d3d12dlss.1: the game's own frame for the present under way (PresentImage), when a DirectX 12 chain presents at
    // its display's size while the game renders smaller; the chain it was given for.
    SceneColor presentImage{};
    IDXGISwapChain* presentImageChain = nullptr;
    // optigaps.1: a chain the menu's proxy can keep at its display's size while the game renders smaller (ScaledChain):
    // OptiScaler's DirectX 12 chain under the proxy. Identity only.
    IDXGISwapChain* scaledChain = nullptr;
    // A chain and seat the feed gave up on (attach refused, or another source feeds the generator).
    IDXGISwapChain* refusedChain = nullptr;
    Seat refusedSeat = Seat::eNone;

    ComPtr<ID3D12CommandAllocator> allocators[kLists];
    layers::Detector screenProbe;
    uint64_t layersSeen = 0, layersUsed = 0;
    bool layersReported = false;
    uint64_t allocatorFence[kLists]{};
    uint64_t listTurn = 0;                     // recordings so far: each takes the next allocator
    uint32_t listSlot = 0;                     // the allocator of the open recording
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    bool resetGenerator = true;
    bool signalPending = false;              // execution accepted but no fence was queued yet
    HANDLE fenceEvent = nullptr;
    bool parked = false;  // detaching a live GPU timed out, keep the owned objects and refuse reuse
    uint64_t resizeFence = 0; // UINT64_MAX if the out-of-band resize still needs a queue marker

    uint32_t width = 0, height = 0;
    uint64_t frame = 0, fed = 0, skippedBusy = 0;
    uint32_t yielded = 0;

    live_policy::Audit audit;
    live_policy::ResourceAudit resources;
    live_policy::Hypothesis hypotheses[live_policy::kMaxHypotheses]{};
    uint32_t hypothesisCount = 0;
    uint64_t velocityKey = 0;
    DXGI_FORMAT velocityFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t velocityWidth = 0, velocityHeight = 0;
    uint64_t depthKey = 0;
    uint64_t motionLayout = 0;
    live_policy::LayoutMemory layouts;       // motionkeep.1: the layouts this velocity texture has been seen in
    DXGI_FORMAT provenFormat = DXGI_FORMAT_UNKNOWN;   // motionkeep.3: the format and reading proven last in this session
    uint32_t provenReading = UINT32_MAX;
    uint64_t cameraUsedFrames = 0;           // frames composed with the game's own camera (live_policy::WorldNear)
    live_policy::AuditState auditLogged = live_policy::AuditState::eLearning;
    bool auditFlipLogged = false;
    uint32_t auditTurnsLogged = 0;
    live_policy::FeedState stateLogged = live_policy::FeedState::eOff;
    uint64_t traceMs = 0;
    // slowspells.1: the frames since the last status line, and the mod's own work by part up to it (cost.h).
    live_policy::FrameSpans spans;
    uint64_t spanAt = 0, spanOwn = 0, costTicks[cost::kParts]{}, costCalls[cost::kParts]{};
    // Which way up the scene's targets are stored (live_policy::DecideFlip), and what the image says of the depth.
    live_policy::Orientation orientation;
    live_policy::DepthContents depthContents;     // whether the scene's depth target holds a scene (flat2d.1)
    live_policy::FlatPicture flatPicture;         // whether the picture is a 2D game's, kept from frame to frame (flat2d.7)
    bool flat = false;                            // the last frame's picture was a 2D game's (flatPicture)
    uint32_t flatLogs = 0;
    live_policy::FlipDecision flip, flipLogged;

    // The switches read again while the game runs (Dlss, DlssMotion, Jitter, JitterFlipX/Y, Flip); the rest is Config().
    live_policy::Settings switches;
    // What the composer's camera-motion fill did since the last status line.
    compose::FillReport fillReport;
    uint64_t switchesMs = 0;
    bool switchesRead = false;
    FILETIME switchesWritten{};

    // DLSS Super Resolution / DLAA.
    live_policy::DlssGate dlss;
    live_policy::RenderRange renderRange{};
    live_policy::DlssQuality rangeQuality = live_policy::DlssQuality::eNone;
    uint32_t rangeWidth = 0, rangeHeight = 0;
    bool rangeHdr = false;
    uint32_t lastInputs = 0;
    bool throughMiss = false;   // depthmiss.1: the frame before lacked the depth and kept the camera
    live_policy::GeneratorDepth optiDepth;
    uint32_t optiDepthNotes = 0;
    uint64_t retainedDepth = 0, retainedMotion = 0;
    // The DLSS mode the menu picked (live_policy::PlanResolution): the game's window, the last ask and where it stands.
    HWND window = nullptr;
    live_policy::DlssMode askedMode = live_policy::DlssMode::eGame;
    uint32_t askedWidth = 0, askedHeight = 0;
    bool resolutionReached = false;
    uint32_t resolutionAsks = 0;
    live_policy::ResolutionStep resolution;
    const char* resolutionLogged = "";
    live_policy::ScaleRecovery scaleRecovery;
    live_policy::OwnScene ownScene;      // indiefix.2: a URP game's scene at a size of the game's own
    // optiupscale.3: the ratio OptiScaler's menu asks for on its route (ModeLocked), settled, and the last one logged.
    live_policy::RatioSettle optiRatio;
    double optiRatioLogged = 0.0;
    ComPtr<ID3D12Resource> dlssOutput;         // rests in UNORDERED_ACCESS
    DXGI_FORMAT dlssOutputFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t dlssOutputWidth = 0, dlssOutputHeight = 0;
    DXGI_FORMAT dlssAskedFormat = DXGI_FORMAT_UNKNOWN, dlssAnswerFormat = DXGI_FORMAT_UNKNOWN;
    bool dlssHeld = false;                     // the seat holds DLSS resources
    uint64_t dlssFence = 0;                    // the fence value behind the last list an evaluation was recorded into
    uint32_t dlssRefused = 0;                  // DLSS frames that failed in a row
    uint64_t dlssFrames = 0;
    live_policy::DlssState dlssLogged = live_policy::DlssState::eOff;
    const char* dlssWhyLogged = "";
    // gameinputs.6: what DLSS's vectors were on the last frame it was asked about, and the last source the log named.
    live_policy::DlssMotion dlssMotion = live_policy::DlssMotion::eNone, dlssMotionLogged = live_policy::DlssMotion::eNone;
    // ue3res.2: the last frame DLSS took the picture camera's vectors (0: none), for the mode's size (ResolutionLocked).
    uint64_t pictureDlssFrame = 0;
    bool engineReady = false;   // fromsoftres.6: a DLSS mode's size was wanted on this chain once (ResolutionLocked)
    uint32_t dlssLogLines = 0;
    // Its image drawn into a back buffer that cannot take a copy of it (B8G8R8A8).
    ComPtr<ID3D12RootSignature> showRoot;
    ComPtr<ID3D12PipelineState> showPipeline;
    ComPtr<ID3D12DescriptorHeap> showViews, showTargets;
    DXGI_FORMAT showFormat = DXGI_FORMAT_UNKNOWN;
    bool showDecodes = false;   // the pipeline writes out of sRGB (SceneColor::decodeOutput)
    ID3D12Resource* showView = nullptr;        // identity: the texture showViews' descriptor was written for
    bool showFailed = false;

    // OptiScaler's FG input (live_opti.h): the chain is OptiScaler's (identity only, never called), its queue is the
    // one its generator reads on, and for a DirectX 11 game the observer's frames cross over through live_opti.
    bool opti = false;
    bool optiD3D11 = false;
    opti_ngx::Session* ngx = nullptr; // independent, owned through the last fenced submission
    bool ngxCopyBack = false;
    bool ngxRecorded = false; // this list may reference NGX resources, including a failed evaluation
    bool optiMenuOpen = false;                 // OptiScaler's menu is drawn into the image the audit would read
    live_policy::OptiGenerate optiGenerate;
    uint64_t optiGiven = 0, optiGenerated = 0, optiFitted = 0, optiStill = 0;
    // optiinput.5: the ages (frames) of the fitted cameras handed over since the last status line, and their lens.
    uint64_t optiAgeSum = 0, optiAgeCount = 0;
    uint32_t optiAgeMax = 0;
    // optiinput.6, since the last status line: frames a camera was solved on, and why the still ones had none
    // (FeedFrame::cameraWhy).
    uint64_t optiSolved = 0, optiNotRunning = 0, optiNoFit = 0, optiTooOld = 0, optiOtherWhy = 0;
    float optiFovDegrees = 0.0f;
    const char* optiFovSource = "stand-in";
    bool optiSuspended = false;  // a rejected present suspends early work until the queue and buffer are verified
    live_opti::QueueDevice optiDevice;
    bool optiBaseLogged = false;
    const char* optiHold = nullptr;
    // optigaps.1: OptiScaler's attach features (OptiFgFeature_*), the frame of the last present that said the game's own
    // upscaler runs through OptiScaler (OptiFgPresent_GameUpscales) and whether that was logged, and its FG output set to
    // none (OptiFgPresent_WithoutFg).
    uint32_t optiFeatures = 0;
    uint64_t optiGameUpscaleFrame = 0;
    bool optiGameUpscalesLogged = false;
    bool optiWithoutFg = false;
    // optigaps.1: the vertical field of view estimated from the fitted cameras' turns on this route (the DLSS-G seat's
    // camfov.1 estimate), the last fit sampled for it, and the one the generator and the upscaler were told last.
    live_policy::LensEstimate optiLens;
    float optiLensLast[11]{};
    bool optiLensLastSet = false;
    float optiFovRadians = 0.0f;

    uint32_t speedFps = 0;                     // gameprofile.7: the rate the game is held at (0: none)

    // Sub-pixel jitter: the offset for the frame after this one, handed to the observer after the present.
    live_policy::JitterOffset jitterNext;
    uint64_t jitterIndex = 0;
    bool jitterDue = false;                    // an offset to set, or one to take back
    bool jitterNextOn = false;
    bool jitterOn = false;                     // the observer has an offset
    bool jitterGivenUpLogged = false;
    // mipbias.1: the texture mip bias the observer holds (settled over frames), and what the log said last.
    mip_bias::Settle mipBias;
    int32_t mipBiasLogged = 0;
    mip_bias::Why mipBiasWhyLogged = mip_bias::Why::eDlssOff;
    uint32_t mipBiasLogLines = 0;
    // The game's own anti-aliasing was left out last frame: DLSS has the game's camera offset, and ours stays off
    // (two offsets would add up, and DLSS can be told only one).
    bool gameJitterInUse = false;
    // gameinputs.6: the jitter the frame the composer recorded last was drawn with (FrameJitterLocked): this frame's
    // picture is compared with that one's, and the step between the two goes to the composer (compose::Inputs).
    float composedJitterX = 0.0f, composedJitterY = 0.0f;
    // The game's window is Unreal Engine's (alpha.29): DLSS takes the place of its anti-aliasing pass, and its stored
    // camera offset is the picture's own (told to DLSS as stored).
    bool unreal = false;

    // The scene event (bridge::SceneEvent): the next frame's composition and DLSS made before its present, the frames
    // made so, and the camera's image size at the last one.
    Prepared prepared;
    uint64_t sceneFrames = 0, sceneShown = 0;
    uint32_t sceneWidth = 0, sceneHeight = 0;
    // Whether DLSS's image reached the screen (SceneShownLocked): misses in a row, the give-up they lead to and its
    // retries (floor.2, live_policy::SceneGiveUp).
    live_policy::SceneGiveUp sceneGiveUp;
    bool sceneMissLogged = false;
    // floor.2: the image the audit, the edges and the depth's way up were last measured against was stored upside
    // down (a Unity camera's texture at the scene event) or the right way up (the presented frame); `imageKnown`:
    // a frame was composed against one since the attach.
    bool imageUpsideDown = false, imageKnown = false;
    // The frame a reading proven on this chain was lost on (live_policy::ResolutionReady).
    uint64_t lostFrame = 0;
    bool learnedOldLogged = false;
    // gameprofile.4: Creation Engine behind the bridge, its resolution set by the mod (creation_screen.h).
    bool creation = false;
    live_policy::ScaleWhileTaken creationScale;
    uint64_t directPasses = 0;   // bridge::DirectPasses() at the last present
    uint64_t engineHintLogged = 0;        // the velocity target HintFromEngine last named a reading for
    // A DirectX 12 game's anti-aliasing pass (d3d12taa.1, TaaEventLocked): passes offered, DLSS run in their place, and
    // the last reason one was refused (said when it changes).
    uint64_t taaOffered = 0, taaTaken = 0;
    // V1.8.1, a DirectX 12 Unreal game: the last frame DLSS took the anti-aliasing pass in, how many in a row, the width
    // the scene had there, and whether the picked mode's screen percentage is set (live_policy::UnrealScale).
    uint64_t taa12Frame = 0;
    uint32_t taa12Run = 0, taa12Width = 0;
    live_policy::UnrealScale unrealScale;
    bool unrealScaleRefused = false;   // said once
    // unrealup.1: temporal upsampling set for a game whose anti-aliasing works at the scene's size, and that size.
    live_policy::UnrealUpsample unrealUpsample;
    uint32_t taa12SceneWidth = 0;
    live_policy::DepthSteady depthSteady;
    live_policy::KeptTaa keptTaa;   // a game's anti-aliasing pass that is found and never taken
    uint32_t depthHolds = 0;
    const char* taaRefused = "";
    // Asking the game for it (live_policy::PlanSceneEvent): asked on, when, the events counted and when they last moved.
    bool eventAsked = false;
    uint64_t eventAskMs = 0, eventsSeen = 0, eventsSeenMs = 0, eventWaitMs = live_policy::kSceneAskMs;
    uint64_t eventsAtAsk = 0;
    uint32_t eventAsks = 0;
    // floor.1, a Unity game's main camera (UnityCameraLocked): what the last ask wished for its motion vectors, and when.
    bool unityVectorsAsked = false;
    uint64_t unityCameraMs = 0;
    // optiinput.6: how steadily the game presents (live_policy::PresentPace). Unity's camera is changed only after
    // kUnitySteadyMs of it; `unityHeld` logs a hold once, until an ask goes out again.
    live_policy::PresentPace pace;
    bool unityHeld = false;
    uint64_t unityHolds = 0;
    // discovery.1: when the facts last went to the report, and the frames the game's own camera was read on.
    uint64_t discoveryMs = 0;
    uint64_t gameCameraFrames = 0;
    // unityview.1: the CameraMotion the last frame was composed with ([SceneFeed] CameraMotion=auto settled by its
    // camera, live_policy::CameraMotionFor), for the status line.
    live_policy::CameraMotion cameraMotionUsed = live_policy::CameraMotion::eGame;
    // gamecam.1: the game's camera checked against the game's own vectors (live_policy::CameraTrust, TrustGameCameraLocked),
    // the last frame it turned by kTurningPixels or more, and the frames it was left out of the composition while it rested.
    live_policy::CameraTrust cameraTrust;
    uint64_t cameraTurnedFrame = 0, cameraLeftOut = 0;

    // V1.8 game inputs (game_inputs.h): the frame the last call of the game's fed (the feed.frame it was made for), its
    // runtime, calls taken and DLSS runs in their place, and the last reason one was not taken (said when it changes).
    uint64_t gameFrame = 0;
    uint32_t gameRuntime = 0;
    uint64_t builtFrame = 0;   // MFG Unlock: the last frame FSR 2 built into the engine was read (the passes stay watched)
    uint64_t gameCalls = 0, gameReplaced = 0, gameFgFrames = 0;
    const char* gameRefused = "";
    uint64_t gameDlss11Frame = 0;   // dlss11input.1: the frame whose inputs the game's DirectX 11 DLSS call brought
    uint32_t gameDlss11Refusals = 0;   // and how often a refusal was logged
    // Calls this frame and the frame before (a game that upscales two views a frame), the taken one's identity, and how
    // many second calls were described.
    uint32_t gameCallsFrame = 0, gameCallsLastFrame = 0, gameExtraLogged = 0;
    const void* gameFirstContext = nullptr;
    const void* gameFirstOutput = nullptr;
    // A taken-over frame generation (game_inputs::Present): whether the game had it on at the last present, and the
    // interface put over the frame. `hudlessCopy` is the frame as the game presented it, before the interface went over
    // it (the HUD-less image when the game hands none); it rests in NON_PIXEL_SHADER_RESOURCE.
    bool gameFgOn = false, gameFgSeen = false;
    ComPtr<ID3D12Resource> hudlessCopy;
    ComPtr<ID3D12PipelineState> uiPipeline;
    DXGI_FORMAT uiFormat = DXGI_FORMAT_UNKNOWN;
    bool uiPremultiplied = false, uiFailed = false;
    ComPtr<ID3D12DescriptorHeap> uiViews, uiTargets;
    const char* uiLogged = "";

    // layerview.1 (layer_view.h): drawn on the last frame, and whether the DLSS-G seat got the frame from before it as
    // its HUD-less image; what the log last said of it (said again when the view, the outcome or its reason changes).
    bool layerViewDrawn = false, layerViewSteady = false;
    const char* layerViewWhy = "";
    live_policy::LayerView layerViewLogged = live_policy::LayerView::eOff;
    bool layerViewDrawnLogged = false;
    const char* layerViewWhyLogged = "";

    std::mutex statusMutex;
    Status status;
};
Feed gFeed;
std::atomic<Seat> gSeat{Seat::eNone};            // for FirstSubmit, which takes no lock
// layerview.1: the colour space last set on a chain through the menu's proxy (ColorSpace), so the layer view writes its
// colours in the chain's encoding. One chain is fed per process; the last one set is the one kept, and a chain the
// proxy lets go of forgets it.
std::mutex gSpaceMutex;
IDXGISwapChain* gSpaceChain = nullptr;
DXGI_COLOR_SPACE_TYPE gSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

bool Hdr10Space(IDXGISwapChain* chain) noexcept
{
    try {
        std::lock_guard lock(gSpaceMutex);
        return chain && chain == gSpaceChain && gSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    } catch (...) { return false; }
}
std::atomic<DWORD> gPresentThread{0};
// V1.8: the bridge's anti-aliasing event on this thread is a XeSS call of the game's on DirectX 11 (OnGameCall11).
thread_local bool tGameCall11 = false;

void SetStatus(Feed& feed, const Status& status) noexcept
{
    std::lock_guard lock(feed.statusMutex);
    feed.status = status;
}

bool SignalPendingLocked(Feed& feed) noexcept
{
    if (!feed.signalPending) return true;
    if (FAILED(feed.queue->Signal(feed.fence.Get(), feed.fenceValue))) return false;
    feed.signalPending = false;
    return true;
}

uint64_t MarkQueueLocked(Feed& feed) noexcept
{
    // A feed-list signal can precede the generator's reads. Put the drain point
    // after them, including any submitted list whose original signal failed.
    if (!feed.fence || !feed.queue || feed.fenceValue >= UINT64_MAX - 1) return UINT64_MAX;
    const uint64_t value = feed.fenceValue + 1;
    if (FAILED(feed.queue->Signal(feed.fence.Get(), value))) return UINT64_MAX;
    feed.fenceValue = value;
    feed.signalPending = false;
    return value;
}

bool DrainLocked(Feed& feed) noexcept
{
    const uint64_t value = MarkQueueLocked(feed);
    return d3d12_fence::Wait(feed.fence.Get(), value, feed.fenceEvent, kDrainMs);
}

// The observer is the DirectX 11 one behind the bridge and behind OptiScaler's own DirectX 11 with DirectX 12 chain.
bool Observes11(const Feed& feed) noexcept { return feed.bridged || feed.optiD3D11; }

// optiupscale.1: OptiScaler's upscaler carries the feed's DLSS on its route (its attach offered one, live_opti.h).
bool OptiUpscales(const Feed& feed) noexcept
{
    const char* why = "";
    return feed.opti && feed.seat == Seat::eOptiScaler && live_opti::UpscalerOffered(why);
}
// What runs the feed's DLSS: the DLSS-G seat's Streamline, or OptiScaler's upscaler on its route.
bool DlssCarried(const Feed& feed) noexcept { return feed.seat == Seat::eDlssg || OptiUpscales(feed); }

// optigaps.1: the same swap chain object, whichever of its interfaces each pointer is (the menu's proxy holds
// OptiScaler's chain through IDXGISwapChain3, OptiScaler names it through IDXGISwapChain).
bool SameChain(IDXGISwapChain* a, IDXGISwapChain* b) noexcept
{
    return live_opti::SameObject(a, b);
}
// optigaps.1: OptiScaler keeps a DirectX 11 game's FG chain at the window's size while the game renders smaller
// (OptiFgFeature_OutputAtWindow, asked with OptiFgOption_OutputAtWindow): the bridge's outputAtWindow on its route.
bool OptiOutputAtWindow(const Feed& feed) noexcept
{
    return feed.optiD3D11 && (feed.optiFeatures & OptiFgFeature_OutputAtWindow) != 0 && Config().scaleOutput && Config().dlss;
}
// optigaps.1: the menu's proxy keeps OptiScaler's DirectX 12 chain at its display's size while the game renders smaller.
bool OptiScaledChain(const Feed& feed) noexcept
{
    return feed.opti && !feed.optiD3D11 && Config().scaleOutput && SameChain(feed.scaledChain, feed.chain);
}
// optigaps.1: the game's own upscaler runs through OptiScaler (OptiFgPresent_GameUpscales on a recent present): as a game
// whose inputs are handed over on the feed's own chains (gameRecent), DLSS and the resolution are the game's then.
bool OptiGameUpscales(const Feed& feed) noexcept
{
    if (feed.ngx) return opti_ngx::gameUpscaling.load(std::memory_order_acquire);
    return feed.opti && feed.optiGameUpscaleFrame && feed.frame >= feed.optiGameUpscaleFrame
        && feed.frame - feed.optiGameUpscaleFrame < kGameRecentFrames;
}
// Once every list an evaluation was recorded into has finished on the GPU.
void ReleaseDlssLocked(const Feed& feed) noexcept
{
    if (feed.ngx) opti_ngx::Release(*feed.ngx);
    else if (feed.seat == Seat::eOptiScaler) live_opti::ReleaseUpscaler();
    else seat_dlssg::ReleaseDlss();
}
// The plug-in preference leaves DlssMode and the host's global ratio alone. In Auto the
// host selects the ratio. Both paths wait for the same stable size before asking the game.
live_policy::DlssMode ModeLocked(Feed& feed, double* scale = nullptr) noexcept
{
    if (scale) *scale = 0.0;
    if (!OptiUpscales(feed)) return feed.switches.dlssMode;
    const double ratio = feed.optiRatio.Update(live_policy::OptiDlssRatio(feed.switches, live_opti::UpscalerRatio), GetTickCount64());
    const live_policy::DlssMode mode = live_policy::DlssModeForScale(1.0 / ratio);
    if (scale && mode != live_policy::DlssMode::eDlaa) *scale = 1.0 / ratio;
    if (ratio != feed.optiRatioLogged) {
        feed.optiRatioLogged = ratio;
        Log(L"OptiScaler scene feed: OptiDlssMode=%ls, ratio %.3f, resolved mode %ls",
            live_policy::OptiDlssModeKey(feed.switches.optiDlssMode), ratio, live_policy::DlssModeKey(mode));
    }
    return mode;
}

void SetObserverJitter(const Feed& feed, float x, float y) noexcept
{
    // The Vulkan observer has the offsets itself: the game records ahead of the presents they would be set at.
    if (feed.vulkan) vulkan_observer::SetJitter(x != 0.0f || y != 0.0f);
    else if (Observes11(feed)) live11::SetJitter(x, y);
    else live12::SetJitter(x, y);
}

void DetachLocked(Feed& feed, const char* why) noexcept
{
    if (!feed.chain) return;
    Log(L"detached from the chain (%hs) after %llu frames, %llu fed, %llu through DLSS", why,
        static_cast<unsigned long long>(feed.frame), static_cast<unsigned long long>(feed.fed),
        static_cast<unsigned long long>(feed.dlssFrames));
    gSeat = Seat::eNone;
    if (Observes11(feed)) unity_screen::ReleaseUrp(feed.window);
    feed.optiFeatures = 0;
    feed.optiGameUpscaleFrame = 0;
    if (feed.unreal) unreal_cvars::Want(false, 100.0f);
    creation_screen::Want(0.0f);
    feed.creation = false;
    feed.creationScale = {};
    feed.unrealScale = {};
    feed.depthSteady = {};
    feed.keptTaa = {};
    feed.taa12Frame = 0;
    feed.taa12Run = feed.taa12Width = 0;
    feed.unrealUpsample = {};
    feed.taa12SceneWidth = 0;
    // The game's viewport is its own again before the observer lets go.
    if (feed.jitterOn || feed.jitterDue) SetObserverJitter(feed, 0.0f, 0.0f);
    feed.jitterOn = feed.jitterDue = feed.jitterNextOn = feed.gameJitterInUse = false;
    feed.jitterNext = {};
    if (!Observes11(feed)) live12::Detach();
    if (feed.seat == Seat::eDlssg) seat_dlssg::ChainReleased();
    if (!DrainLocked(feed) && feed.device && SUCCEEDED(feed.device->GetDeviceRemovedReason())) {
        // The proxy is about to release the chain and OptiScaler can revoke its callbacks.
        // Detach those borrowed objects now. Never reuse this feed's outstanding GPU objects.
        if (feed.optiD3D11) live_opti::Detach11(false);
        if (feed.opti) live_opti::ForgetUpscaler();
        feed.chain = nullptr;
        feed.chain3 = nullptr;
        feed.presentImage = SceneColor{};
        feed.presentImageChain = feed.scaledChain = nullptr;
        feed.prepared = Prepared{};
        feed.seat = Seat::eNone;
        feed.parked = true;
        gNoSeatWhy = "gpu_detach_timeout";
        SetStatus(feed, Status{});
        Log(L"GPU work still outstanding at detach, holding SceneFeed resources until restart");
        return;
    }
    // After the drain: OptiScaler's queue no longer reads what crossed over.
    if (feed.optiD3D11) live_opti::Detach11();
    // After the drain: nothing on the GPU still reads what DLSS holds.
    if (feed.ngx) opti_ngx::Close(feed.ngx);
    else if (feed.dlssHeld) ReleaseDlssLocked(feed);
    feed.dlssHeld = false;
    // optiupscale.1: OptiScaler's entry points go with its swap chain.
    if (feed.opti) live_opti::ForgetUpscaler();
    feed.dlss = live_policy::DlssGate{};
    feed.rangeQuality = live_policy::DlssQuality::eNone;
    feed.renderRange = {};
    feed.lastInputs = 0;
    feed.retainedDepth = feed.retainedMotion = 0;
    feed.prepared = Prepared{};
    feed.dlssOutput.Reset();
    feed.dlssOutputFormat = DXGI_FORMAT_UNKNOWN;
    feed.dlssOutputWidth = feed.dlssOutputHeight = 0;
    feed.showPipeline.Reset();
    feed.showRoot.Reset();
    feed.showViews.Reset();
    feed.showTargets.Reset();
    feed.showFormat = DXGI_FORMAT_UNKNOWN;
    feed.showView = nullptr;
    feed.showFailed = false;
    // layerview.1: the view's textures and pipelines (the drain above covers every list that used them).
    feed.screenProbe.Release();
    feed.layersSeen = feed.layersUsed = 0;
    feed.layersReported = false;
    layer_view::Release();
    feed.layerViewDrawn = feed.layerViewSteady = false;
    feed.layerViewWhy = feed.layerViewWhyLogged = "";
    feed.layerViewLogged = live_policy::LayerView::eOff;
    feed.layerViewDrawnLogged = false;
    // V1.8 game inputs: the interface over a taken-over frame generation's frames.
    feed.hudlessCopy.Reset();
    feed.uiPipeline.Reset();
    feed.uiViews.Reset();
    feed.uiTargets.Reset();
    feed.uiFormat = DXGI_FORMAT_UNKNOWN;
    feed.uiFailed = false;
    feed.uiLogged = "";
    feed.gameFrame = feed.gameDlss11Frame = feed.builtFrame = 0;
    feed.gameRefused = "";
    feed.gameFgSeen = feed.gameFgOn = false;
    compose::Destroy();
    feed.list.Reset();
    for (auto& allocator : feed.allocators) allocator.Reset();
    feed.fence.Reset();
    if (feed.fenceEvent) { CloseHandle(feed.fenceEvent); feed.fenceEvent = nullptr; }
    feed.chain3 = nullptr;
    feed.presentImage = SceneColor{};
    feed.presentImageChain = nullptr;
    feed.queue.Reset();
    feed.optiDevice = {};
    feed.device.Reset();
    feed.chain = nullptr;
    feed.seat = Seat::eNone;
    feed.bridged = feed.vulkan = false;
    feed.opti = feed.optiD3D11 = feed.optiMenuOpen = false;
    feed.optiGenerate = live_policy::OptiGenerate{};
    feed.hypothesisCount = 0;
    feed.velocityKey = feed.depthKey = feed.motionLayout = 0;
    feed.resources = {};
    Status status;
    const Gate& gate = TheGate();
    status.wanted = gate.wanted;
    status.refusal = gate.refusal;
    SetStatus(feed, status);
}

// The scene event's two ends (defined with the frame's work below): the bridge's handler and unity_screen's callback.
bool OnSceneColour(const SceneColor& scene, ID3D12Resource* target) noexcept;
void OnUnitySceneEvent();
// A DirectX 12 game's anti-aliasing pass, DLSS's place (d3d12taa.1, defined with the frame's work below).
live12::TaaAnswer OnTaaPass12(const live12::TaaPass& pass) noexcept;
game_inputs::Answer OnBuiltUpscale12(const game_inputs::Call& call) noexcept;
// optigaps.1: Unreal's DirectX 11 anti-aliasing pass on OptiScaler's route (defined with the frame's work below).
bool OnTaaPass11(const live11::TaaPass& pass) noexcept;
bool OnScaleDraw11(const live11::ColourPass& pass, ID3D11ShaderResourceView** read) noexcept;
bool GameUpsideDownLocked(const Feed& feed) noexcept;   // V1.8 game inputs (below)

// With no FG provider, leave the D3D11 chain in the game. The side device is
// only for composition and NGX, and must be on the exact D3D11 adapter.
bool MakeSideQueue(ID3D11Device* device, ID3D12CommandQueue** queue) noexcept
{
    single_overlay::InternalScope internal;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) || !adapter
        || FAILED(adapter->GetDesc(&desc)) || (!desc.AdapterLuid.LowPart && !desc.AdapterLuid.HighPart)) return false;
    const HMODULE system = single_module::LoadSystemModule(L"d3d12.dll");
    const auto create = system ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(system, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> side;
    if (!create || FAILED(create(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&side))) || !side) return false;
    const auto luid = side->GetAdapterLuid();
    const D3D12_COMMAND_QUEUE_DESC direct{D3D12_COMMAND_LIST_TYPE_DIRECT};
    return luid.LowPart == desc.AdapterLuid.LowPart && luid.HighPart == desc.AdapterLuid.HighPart
        && SUCCEEDED(side->CreateCommandQueue(&direct, IID_PPV_ARGS(queue))) && *queue;
}

// `opti`: OptiScaler's FG swap chain (OptiFgInput_Attach). `chain` is then the chain the game presents with, kept for
// identity and (DirectX 11) its buffer 0, and `queue` the one OptiScaler's generator reads on.
bool AttachLocked(Feed& feed, IDXGISwapChain* chain, IUnknown* queue, Seat seat, const OptiFgAttach* opti = nullptr) noexcept
{
    const auto refuse = [&](const char* step) {
        Log(L"not attached to the %hs chain: %hs", live_policy::SeatName(seat), step);
        if (seat == Seat::eOptiScaler && !opti) gNoSeatWhy = step;
        feed.refusedChain = chain;
        feed.refusedSeat = seat;
        return false;
    };
    if (feed.parked) return refuse("gpu_detach_timeout");
    if (!chain || !queue) return refuse("arguments");
    std::wstring antiCheat;
    if (census::AntiCheatRunning(antiCheat)) return refuse("anti_cheat");
    ComPtr<ID3D12CommandQueue> native;
    const bool independent = seat == Seat::eOptiScaler && !opti;
    ComPtr<ID3D11Device> game11;
    ComPtr<ID3D11DeviceContext> immediate;
    if (independent && !OptiUpscaleOnly()) return refuse("opti_route");
    if (independent && SUCCEEDED(queue->QueryInterface(IID_PPV_ARGS(&game11))) && game11) {
        ComPtr<ID3D11Device> owner;
        if (!Config().bridgeD3D11 || FAILED(chain->GetDevice(IID_PPV_ARGS(&owner)))
            || !live_opti::SameObject(owner.Get(), game11.Get())) return refuse("d3d11_owner");
        game11->GetImmediateContext(&immediate);
        if (!immediate || !MakeSideQueue(game11.Get(), &native)) return refuse("d3d11_side_queue");
    } else if (FAILED(queue->QueryInterface(IID_PPV_ARGS(&native))) || !native) return refuse("queue");
    ComPtr<ID3D12Device> device;
    const HRESULT deviceResult = native->GetDevice(IID_PPV_ARGS(&device));
    if (deviceResult != S_OK || !device) {
        if (opti) Log(L"OptiScaler attach queue GetDevice=0x%08X device=%d", unsigned(deviceResult), int(device != nullptr));
        return refuse("device");
    }
    ComPtr<IDXGISwapChain3> chain3;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    const bool optiD3D11 = game11 || (opti && opti->api == uint32_t(OptiFgApi_Dx11));
    live_opti::QueueDevice optiDevice;
    bool viaBase = false;
    if (native->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return refuse("not_direct_queue");
    if (opti) {
        if (!optiD3D11 && opti->api != uint32_t(OptiFgApi_Dx12)) return refuse("unknown_opti_api");
        if (!live_opti::DirectNode(native->GetDesc(), device->GetNodeCount())) return refuse("opti_queue_node");
        optiDevice = live_opti::QueueDevice(device.Get());
        if (!optiDevice.Matches(static_cast<ID3D12Device*>(opti->d3d12Device), viaBase)) return refuse("opti_device");
        Log(L"OptiScaler attach device matched by %ls, queue node mask=0x%X", viaBase ? L"public base" : L"COM identity",
            native->GetDesc().NodeMask);
        desc.Width = opti->width;
        desc.Height = opti->height;
        desc.Format = DXGI_FORMAT(opti->format);
        if (!desc.Width || !desc.Height) return refuse("size");
        if (optiD3D11 && (!opti->d3d11Device || !opti->d3d11Context)) return refuse("d3d11_device");
    } else if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain3))) || !chain3 || FAILED(chain3->GetDesc1(&desc)) || !desc.Width
        || !desc.Height)
        return refuse("swapchain3");
    const bool bridged = !opti && bridge::Active() && bridge::Queue() == native.Get();
    if (optiD3D11 && !Config().bridgeD3D11) return refuse("d3d11_switched_off");
    if (!bridged && !optiD3D11 && !Config().takeD3D12) return refuse("d3d12_switched_off");
    // OptiScaler's own runtimes would look like the game's here; the player's choice of the input decided (DecideGate).
    if (!bridged && !opti && !independent && !Config().force && InputModuleLoaded()) return refuse("game_inputs_loaded");
    if (independent && !game11) {
        ComPtr<ID3D12Resource> buffer;
        ComPtr<ID3D12Device> owner;
        if (FAILED(chain3->GetBuffer(chain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))) || !buffer
            || !single_overlay::native::OwnerDevice(buffer.Get(), owner) || !live_opti::SameObject(owner.Get(), device.Get()))
            return refuse("d3d12_owner");
    }

    const char* why = "";
    if (!compose::Create(device.Get(), why)) return refuse(why && why[0] ? why : "compose");
    if (independent && !(feed.ngx = opti_ngx::Open(device.Get()))) {
        compose::Destroy();
        return refuse("optiscaler_ngx_setup");
    }
    bool objects = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&feed.fence)));
    for (auto& allocator : feed.allocators)
        objects = objects && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    objects = objects && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, feed.allocators[0].Get(), nullptr,
        IID_PPV_ARGS(&feed.list)));
    if (objects) objects = SUCCEEDED(feed.list->Close());
    feed.fenceEvent = objects ? CreateEventW(nullptr, FALSE, FALSE, nullptr) : nullptr;
    bool observed = true;
    if (objects && feed.fenceEvent) {
        if (game11)
            observed = live_opti::Attach11(game11.Get(), immediate.Get(), chain, device.Get(), native.Get(), desc.Width, desc.Height, true);
        else if (optiD3D11)
            observed = live_opti::Attach11(static_cast<ID3D11Device*>(opti->d3d11Device),
                static_cast<ID3D11DeviceContext*>(opti->d3d11Context), chain, device.Get(), native.Get(), desc.Width, desc.Height);
        else if (!bridged)
            observed = live12::Attach(chain, native.Get(), desc.Width, desc.Height);
    }
    if (!objects || !feed.fenceEvent || !observed) {
        opti_ngx::Close(feed.ngx);
        compose::Destroy();
        feed.list.Reset();
        for (auto& allocator : feed.allocators) allocator.Reset();
        feed.fence.Reset();
        if (feed.fenceEvent) { CloseHandle(feed.fenceEvent); feed.fenceEvent = nullptr; }
        return refuse(objects ? "observer" : "command_objects");
    }
    if (bridged) {
        bridge::SetSceneHandler(&OnSceneColour);
        unity_screen::SetSceneDone(&OnUnitySceneEvent);
    } else if (optiD3D11) {
        unity_screen::SetSceneDone(&OnUnitySceneEvent);
        // optigaps.1: Unreal's anti-aliasing pass, DLSS's place as behind the bridge (alpha.29).
        live11::SetTaaHandler(&OnTaaPass11);
    } else {
        live12::SetTaaHandler(&OnTaaPass12);   // d3d12taa.1; on OptiScaler's route with its upscaler (optiupscale.1)
        if (!opti) live12::SetUpscalerHandler(&OnBuiltUpscale12);   // MFG Unlock: FSR 2 built into the engine
    }
    // optiupscale.1: OptiScaler's upscale entry points, if its attach brought them (optigaps.1: and its features).
    if (opti) live_opti::NoteUpscaler(*opti);
    if (independent) {
        live_opti::NoteNgx();
        Log(L"OptiScaler NGX upscaling only attached: DirectX %u, %ux%u", game11 ? 11u : 12u, desc.Width, desc.Height);
    }
    feed.chain = chain;
    feed.chain3 = chain3.Get();   // the same object as `chain` (null on OptiScaler's); the local reference ends here
    feed.queue = native;
    feed.device = device;
    feed.seat = seat;
    feed.bridged = bridged;
    feed.vulkan = bridged && vulkan_front::Active();
    feed.opti = opti != nullptr || independent;
    feed.optiD3D11 = optiD3D11;
    feed.optiDevice = std::move(optiDevice);
    feed.optiBaseLogged = false;
    feed.optiHold = nullptr;
    feed.optiDepth = {};
    feed.optiDepthNotes = 0;
    feed.optiMenuOpen = false;
    feed.optiGenerate = live_policy::OptiGenerate{};
    feed.optiGiven = feed.optiGenerated = feed.optiFitted = feed.optiStill = 0;
    feed.optiAgeSum = feed.optiAgeCount = 0;
    feed.optiAgeMax = 0;
    feed.optiSolved = feed.optiNotRunning = feed.optiNoFit = feed.optiTooOld = feed.optiOtherWhy = 0;
    feed.optiSuspended = false;
    feed.resizeFence = 0;
    feed.optiFeatures = opti ? live_opti::Features() : 0u;
    feed.optiGameUpscaleFrame = 0;
    feed.optiGameUpscalesLogged = false;
    feed.optiWithoutFg = independent;
    feed.optiLens = live_policy::LensEstimate{};
    feed.optiLensLastSet = false;
    feed.optiFovRadians = 0.0f;
    feed.width = desc.Width;
    feed.height = desc.Height;
    feed.frame = feed.fed = feed.skippedBusy = 0;
    feed.fenceValue = 0;
    feed.resetGenerator = true;
    feed.signalPending = false;
    for (auto& value : feed.allocatorFence) value = 0;
    feed.yielded = 0;
    feed.hypothesisCount = 0;
    feed.velocityKey = feed.depthKey = feed.motionLayout = 0;
    feed.resources = {};
    feed.velocityFormat = DXGI_FORMAT_UNKNOWN;
    feed.auditLogged = live_policy::AuditState::eLearning;
    feed.auditFlipLogged = false;
    feed.auditTurnsLogged = 0;
    feed.orientation.Reset();
    feed.cameraTrust = live_policy::CameraTrust{};
    feed.cameraTurnedFrame = feed.cameraLeftOut = feed.cameraUsedFrames = 0;
    feed.fillReport = compose::FillReport{};
    feed.gameCallsFrame = feed.gameCallsLastFrame = 0;
    feed.flip = feed.flipLogged = live_policy::FlipDecision{};
    feed.stateLogged = live_policy::FeedState::eOff;
    feed.traceMs = GetTickCount64();
    feed.refusedChain = nullptr;
    feed.switches = Config();
    feed.switchesMs = 0;
    feed.switchesRead = false;
    feed.dlss = live_policy::DlssGate{};
    feed.rangeQuality = live_policy::DlssQuality::eNone;
    feed.renderRange = {};
    feed.lastInputs = 0;
    feed.retainedDepth = feed.retainedMotion = 0;
    feed.window = nullptr;
    if (opti) feed.window = static_cast<HWND>(opti->window);
    else if (FAILED(chain3->GetHwnd(&feed.window))) feed.window = nullptr;
    feed.unreal = false;
    // optigaps.1: on OptiScaler's route too (its attach names the game's window).
    if (feed.window) {
        wchar_t className[64]{};
        feed.unreal = GetClassNameW(feed.window, className, int(std::size(className))) > 0 && !wcscmp(className, L"UnrealWindow");
        if (feed.unreal) Log(L"the game's window is Unreal Engine's: DLSS runs at its anti-aliasing pass while a DLSS mode is picked");
        // Its screen percentage, temporal upsampling and compute anti-aliasing are set in the engine itself (alpha.30).
        if (feed.unreal) unreal_cvars::Find();
        // seatlatency.2: the DLSS-G seat sets this game's latency markers; its frames start at the window's message
        // pump, where the game's input comes in.
        if (seat == Seat::eDlssg) latency_probe::WatchInput(feed.window);
    }
    feed.askedMode = live_policy::DlssMode::eGame;
    feed.askedWidth = feed.askedHeight = 0;
    feed.resolutionReached = false;
    feed.resolutionAsks = 0;
    feed.resolution = live_policy::ResolutionStep{};
    feed.resolutionLogged = "";
    feed.scaleRecovery = {};
    feed.ownScene = {};
    feed.optiRatio.Reset();
    feed.optiRatioLogged = 0.0;
    feed.dlssAskedFormat = feed.dlssAnswerFormat = DXGI_FORMAT_UNKNOWN;
    feed.dlssHeld = false;
    feed.dlssFence = 0;
    feed.listTurn = 0;
    feed.listSlot = 0;
    feed.prepared = Prepared{};
    feed.sceneWidth = feed.sceneHeight = 0;
    feed.sceneGiveUp = live_policy::SceneGiveUp{};
    feed.sceneMissLogged = false;
    feed.imageUpsideDown = feed.imageKnown = false;
    feed.lostFrame = 0;
    feed.eventAsked = false;   // asked again for this chain (on again is harmless: the buffer is taken off first)
    feed.eventAskMs = feed.eventsSeenMs = 0;
    feed.eventsSeen = feed.eventsAtAsk = unity_screen::Events();
    feed.eventWaitMs = live_policy::kSceneAskMs;
    feed.unityVectorsAsked = false;
    feed.unityCameraMs = 0;
    feed.pace = live_policy::PresentPace{};
    feed.unityHeld = false;
    feed.unityHolds = 0;
    feed.dlssRefused = 0;
    feed.dlssFrames = 0;
    feed.dlssLogged = live_policy::DlssState::eOff;
    feed.dlssWhyLogged = "";
    feed.dlssMotion = feed.dlssMotionLogged = live_policy::DlssMotion::eNone;
    feed.pictureDlssFrame = 0;
    feed.engineReady = false;
    feed.dlssLogLines = 0;
    feed.jitterNext = {};
    feed.jitterIndex = 0;
    feed.jitterDue = feed.jitterNextOn = feed.jitterOn = feed.jitterGivenUpLogged = feed.gameJitterInUse = false;
    feed.composedJitterX = feed.composedJitterY = 0.0f;
    feed.mipBias.Reset();
    feed.mipBiasWhyLogged = mip_bias::Why::eDlssOff;
    feed.mipBiasLogged = 0;
    feed.mipBiasLogLines = 0;
    gSeat = seat;
    Log(L"attached: seat=%hs api=%hs size=%ux%u format=%u buffers=%u", live_policy::SeatName(seat),
        bridged ? "d3d11 bridge" : optiD3D11 ? "d3d11 via optiscaler" : "d3d12", desc.Width, desc.Height, unsigned(desc.Format),
        desc.BufferCount);
    return true;
}

// The hypothesis a reading is against the other way up of the image (live_policy::MirrorMap), or `index` itself
// when the set has no counterpart for it.
uint32_t TurnedReading(const Feed& feed, uint32_t index) noexcept
{
    uint32_t map[live_policy::kMaxHypotheses]{};
    if (index >= feed.hypothesisCount || !live_policy::MirrorMap(feed.hypotheses, feed.hypothesisCount, map)) return index;
    return map[index];
}

// Saved hints include the observer route and temporal pass layout. No process addresses
// are persisted and no hint can qualify motion until current images agree.
constexpr const wchar_t* kLearnedScreen = L"@screen";
uint64_t ReadingLayout(const Feed& feed, const SceneCapture& capture) noexcept
{
    const uint64_t layout = Observes11(feed) ? live11::PassLayout() : live12::PassLayout();
    const uint32_t route = feed.optiD3D11 ? 3 : feed.bridged ? 2 : feed.opti ? 4 : 1;
    const bool sameGrid = capture.depthWidth == capture.velocityWidth && capture.depthHeight == capture.velocityHeight;
    const bool offset = capture.depthLeft || capture.depthTop || capture.velocityLeft || capture.velocityTop;
    return live_policy::ReadingSignature(route,layout,capture.depthRead,sameGrid,offset);
}

// The reading proven on an earlier run of this game: [SceneFeed] LearnedMotion in RTX40MFG-UI.ini (the game's own),
// "<velocity view format>:<reading>@screen", the reading as it is against the presented frame (floor.2). The index of
// that reading among this texture's hypotheses, against the image the feed compares with now, or -1. One without
// "@screen" (written before floor.2) is not used: it may be the reading against a Unity camera's texture, which is
// upside down, and carried against the presented frame it bent every vector the wrong way until the watch dropped it
// (Subnautica, 5 Dec 2026, 48 s).
int LearnedReading(Feed& feed, DXGI_FORMAT format) noexcept
{
    try {
        const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
        if (path.empty()) return -1;
        wchar_t value[96]{};
        GetPrivateProfileStringW(L"SceneFeed", L"LearnedMotion", L"", value, DWORD(std::size(value)), path.c_str());
        unsigned stored = 0;
        wchar_t name[80]{};
        if (swscanf_s(value, L"%u:%79ls", &stored, name, unsigned(std::size(name))) != 2 || stored != unsigned(format)) return -1;
        wchar_t* const marker = wcsstr(name, kLearnedScreen);
        wchar_t suffix[32]{};
        swprintf_s(suffix, L"%ls/%016llx", kLearnedScreen, static_cast<unsigned long long>(feed.motionLayout));
        if (!marker || wcscmp(marker, suffix)) {
            if (!feed.learnedOldLogged) {
                feed.learnedOldLogged = true;
                Log(L"[SceneFeed] LearnedMotion=%ls belongs to another render layout; learning this one", value);
            }
            return -1;
        }
        *marker = 0;
        for (uint32_t index = 0; index < feed.hypothesisCount; ++index) {
            char reading[32]{};
            live_policy::DescribeHypothesis(feed.hypotheses[index], reading, std::size(reading));
            wchar_t wide[40]{};
            swprintf_s(wide, L"%hs", reading);
            if (wcscmp(wide, name)) continue;
            // Against the presented frame as kept; against an image stored upside down, its counterpart.
            return int(feed.imageUpsideDown ? TurnedReading(feed, index) : index);
        }
    } catch (...) {}
    return -1;
}

// A reading proven, with which way up the texture is settled: kept for the next run (LearnedReading), as it is against
// the presented frame.
void KeepLearnedReading(const Feed& feed) noexcept
{
    try {
        const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
        if (path.empty() || feed.audit.Best() >= feed.hypothesisCount) return;
        if (feed.hypotheses[feed.audit.Best()].declared) return;   // a game's call declares its own every run (V1.8)
        const uint32_t best = feed.imageUpsideDown ? TurnedReading(feed, feed.audit.Best()) : feed.audit.Best();
        char reading[32]{};
        live_policy::DescribeHypothesis(feed.hypotheses[best], reading, std::size(reading));
        wchar_t value[96]{}, kept[96]{};
        swprintf_s(value, L"%u:%hs%ls/%016llx", unsigned(feed.velocityFormat), reading, kLearnedScreen,
            static_cast<unsigned long long>(feed.motionLayout));
        GetPrivateProfileStringW(L"SceneFeed", L"LearnedMotion", L"", kept, DWORD(std::size(kept)), path.c_str());
        if (!wcscmp(value, kept)) return;
        if (WritePrivateProfileStringW(L"SceneFeed", L"LearnedMotion", value, path.c_str()))
            Log(L"the proven reading is kept for the next run: [SceneFeed] LearnedMotion=%ls", value);
    } catch (...) {}
}

// gameprofile.1: with nothing kept from an earlier run, the reading the game's engine is known to use is the one expected
// (Audit::Hint). It is proven sooner where the picture bears it out, and not at all where it does not.
void HintFromEngine(Feed& feed) noexcept
{
    live_policy::Hypothesis usual;
    if (!feed.hypothesisCount || feed.hypotheses[0].declared
        || !engine_motion::UsualReading(discovery::MotionFamily(), feed.velocityFormat, usual)) return;
    const uint32_t index = engine_motion::IndexOf(feed.hypotheses, feed.hypothesisCount, usual);
    if (index >= feed.hypothesisCount) return;
    // Named against the presented frame; against an image stored upside down, its counterpart.
    feed.audit.Hint(feed.imageUpsideDown ? TurnedReading(feed, index) : index);
    if (feed.engineHintLogged == feed.velocityKey) return;
    feed.engineHintLogged = feed.velocityKey;
    char reading[32]{};
    live_policy::DescribeHypothesis(usual, reading, std::size(reading));
    Log(L"velocity candidate #%llu: %hs is expected, the reading %hs is known to use; the picture decides",
        static_cast<unsigned long long>(feed.velocityKey), reading, engine_motion::FamilyName(discovery::MotionFamily()));
}

void RestartAudit(Feed& feed, const SceneCapture& capture, uint64_t frame) noexcept
{
    // V1.8 game inputs: the vectors a game handed its upscaler or frame generator come with the scale it declared. That
    // reading starts proven (as a reading proven on an earlier run does), so the generator and DLSS do not wait for
    // movement to prove it; every frame is compared until its way up is settled, and the watch drops it, back to the
    // other readings, where the picture does not bear it out.
    if (capture.gameInput) {
        feed.motionLayout = 0;
        feed.resources = {};
        feed.velocityKey = capture.velocityKey;
        feed.velocityFormat = capture.velocityFormat;
        feed.velocityWidth = capture.velocityWidth;
        feed.velocityHeight = capture.velocityHeight;
        feed.hypothesisCount = live_policy::BuildDeclaredHypotheses(capture.velocityFormat, capture.gameScaleX, capture.gameScaleY,
            feed.hypotheses);
        feed.audit.Carry(feed.hypothesisCount, feed.hypotheses, 0, false);
        feed.auditLogged = feed.audit.State();
        feed.auditFlipLogged = feed.audit.FlipKnown();
        feed.auditTurnsLogged = 0;
        compose::ResetHistory();
        Log(L"velocity of the game's %hs call format=%u %ux%u: its declared reading (scale %.4f, %.4f) is taken as proven, "
            L"%u readings in all; the watch checks it against the picture", game_inputs::RuntimeName(game_inputs::Runtime(capture.gameInput)),
            unsigned(capture.velocityFormat), capture.velocityWidth, capture.velocityHeight, double(capture.gameScaleX),
            double(capture.gameScaleY), feed.hypothesisCount);
        return;
    }
    // A proven texture of this format replaced by one of another size (the game's resolution changed, as the menu's
    // DLSS mode asks): the same reading, carried over, so DLSS goes on without waiting for movement to prove it.
    const uint64_t layout = ReadingLayout(feed,capture);
    const bool carry = feed.hypothesisCount && feed.audit.State() == live_policy::AuditState::eProven
        && feed.motionLayout == layout && feed.velocityKey == capture.velocityKey
        && feed.velocityFormat == capture.velocityFormat
        && (feed.velocityWidth != capture.velocityWidth || feed.velocityHeight != capture.velocityHeight);
    const uint32_t best = feed.audit.Best();
    const bool flipKnown = feed.audit.FlipKnown();
    char decoding[32]{};
    if (carry) live_policy::DescribeHypothesis(feed.hypotheses[best], decoding, std::size(decoding));
    const uint32_t oldWidth = feed.velocityWidth, oldHeight = feed.velocityHeight;

    feed.velocityKey = capture.velocityKey;
    feed.velocityFormat = capture.velocityFormat;
    feed.velocityWidth = capture.velocityWidth;
    feed.velocityHeight = capture.velocityHeight;
    feed.hypothesisCount = live_policy::BuildHypotheses(capture.velocityFormat, feed.hypotheses);
    // A reading proven on an earlier run of this game starts proven too, with which way up the texture is left open:
    // every frame is then compared, as while learning, so a reading that does not fit this run's texture is dropped
    // within a few pairs of movement (Watch), and DLSS does not wait for the picture to prove it again.
    feed.motionLayout = layout;
    feed.layouts.Restart(layout);
    const int learned = carry ? -1 : LearnedReading(feed, capture.velocityFormat);
    const bool takeover = feed.resources.Take(capture.velocityKey,capture.velocityWidth,capture.velocityHeight,
        capture.velocityFormat,layout,frame,feed.audit);
    if (takeover) Log(L"alternate motion verified: key=%llu pairs=%u ratio=%.3f",
        static_cast<unsigned long long>(capture.velocityKey),feed.audit.Pairs(),feed.audit.BestRatio());
    else if (carry) feed.audit.Carry(feed.hypothesisCount, feed.hypotheses, best, flipKnown);
    else {
        feed.audit.Start(feed.hypothesisCount, feed.hypotheses);
        if (learned >= 0) feed.audit.Hint(uint32_t(learned));
        if (feed.provenFormat == capture.velocityFormat)
            feed.audit.Hold(feed.imageUpsideDown ? TurnedReading(feed, feed.provenReading) : feed.provenReading);
    }
    feed.auditLogged = feed.audit.State();
    feed.auditFlipLogged = feed.audit.FlipKnown();
    feed.auditTurnsLogged = 0;
    // motionkeep.3: another texture of the same size over the same picture: only the audit starts again, the camera and
    // the picture's history go on.
    compose::ResetHistory(oldWidth != capture.velocityWidth || oldHeight != capture.velocityHeight);
    if (carry)
        Log(L"velocity candidate #%llu format=%u %ux%u draws=%u: the proof of %hs at %ux%u carried over (the game's resolution "
            L"changed); the watch keeps checking it", static_cast<unsigned long long>(capture.velocityKey),
            unsigned(capture.velocityFormat), capture.velocityWidth, capture.velocityHeight, capture.velocityDraws, decoding,
            oldWidth, oldHeight);
    else if (learned >= 0) {
        char reading[32]{};
        live_policy::DescribeHypothesis(feed.hypotheses[learned], reading, std::size(reading));
        Log(L"velocity candidate #%llu format=%u %ux%u draws=%u: revalidating %hs from [SceneFeed] LearnedMotion",
            static_cast<unsigned long long>(capture.velocityKey), unsigned(capture.velocityFormat), capture.velocityWidth,
            capture.velocityHeight, capture.velocityDraws, reading);
    } else
        Log(L"velocity candidate #%llu format=%u %ux%u draws=%u: audit started with %u decodings",
            static_cast<unsigned long long>(capture.velocityKey), unsigned(capture.velocityFormat), capture.velocityWidth,
            capture.velocityHeight, capture.velocityDraws, feed.hypothesisCount);
}

// Every reading's cost as a share of "nothing moved" and the pairs it won, eight to a line: what a verdict rests on.
void LogReadings(const Feed& feed) noexcept
{
    wchar_t line[700]{};
    size_t used = 0;
    for (uint32_t index = 0; index < feed.hypothesisCount; ++index) {
        char name[32]{};
        live_policy::DescribeHypothesis(feed.hypotheses[index], name, std::size(name));
        const int wrote = _snwprintf_s(line + used, std::size(line) - used, _TRUNCATE, L" %hs=%.3f/%u", name,
            feed.audit.Ratio(index), feed.audit.Wins(index));
        if (wrote > 0) used += size_t(wrote);
        if ((index + 1) % 8 == 0 || index + 1 == feed.hypothesisCount) {
            Log(L"audit readings (cost/pairs won):%ls", line);
            used = 0;
            line[0] = 0;
        }
    }
}

void Trace(Feed& feed, const live_policy::FeedDecision& decision, const SceneCapture& capture, const Status& status) noexcept
{
    char observer[640]{};   // room for the observer's last fields, the jitter it saw and its anti-aliasing pass (d3d12taa.1)
    if (feed.vulkan) vulkan_front::Describe(observer, std::size(observer));
    else if (feed.bridged) bridge::Describe(observer, std::size(observer));
    else if (feed.optiD3D11) live_opti::Describe11(observer, std::size(observer));
    else live12::Describe(observer, std::size(observer));
    const seat_dlssg::Status dlssg = feed.seat == Seat::eDlssg ? seat_dlssg::Snapshot() : seat_dlssg::Status{};
    // slowspells.1: the frames since the last status line, the longest of them, and what the mod's own work took of it
    // and of a frame, part by part (cost.h; the calls a frame after each).
    {
        double each[cost::kParts]{}, calls[cost::kParts]{};
        const double frames = feed.spans.frames ? double(feed.spans.frames) : 1.0;
        for (uint32_t part = 0; part < cost::kParts; ++part) {
            const uint64_t ticks = cost::gTicks[part].load(std::memory_order_relaxed), made = cost::gCalls[part].load(std::memory_order_relaxed);
            each[part] = cost::Milliseconds(ticks - feed.costTicks[part]) / frames;
            calls[part] = double(made - feed.costCalls[part]) / frames;
            feed.costTicks[part] = ticks;
            feed.costCalls[part] = made;
        }
        Log(L"status frame_time frames=%u mean=%.1f ms slowest=%.1f ms (the mod's own work in it %.1f ms) over_50ms=%u | the mod's own "
            L"work a frame %.2f ms: buffers %.2f ms in %.0f, targets %.2f ms in %.0f, passes %.2f ms in %.0f, present %.2f ms in %.0f",
            feed.spans.frames, feed.spans.total / frames, feed.spans.slowest, feed.spans.slowestOwn, feed.spans.slow,
            feed.spans.own / frames, each[cost::kBuffers], calls[cost::kBuffers], each[cost::kTargets], calls[cost::kTargets],
            each[cost::kPasses], calls[cost::kPasses], each[cost::kPresent], calls[cost::kPresent]);
        feed.spans = live_policy::FrameSpans{};
    }
    // The module's log keeps 768 characters of a line: which way up the scene's targets are goes on one of its own.
    Log(L"status targets: depth read %hs (on the word of: %hs, setting=%hs) | edges say %hs, votes as_stored=%u mirrored=%u "
        L"neither=%u | velocity way_up=%hs turns=%u rejections=%u losses=%u watch=%.3f windows=%u",
        feed.flip.flipped ? "mirrored" : "as_stored", live_policy::FlipSourceName(feed.flip.source),
        live_policy::FlipName(feed.switches.flip), live_policy::OrientName(feed.orientation.Verdict()),
        feed.orientation.Votes(false), feed.orientation.Votes(true), feed.orientation.Neither(),
        feed.audit.FlipKnown() ? "known" : feed.audit.FlipOpen() ? "open" : "-", feed.audit.Turns(), feed.audit.Rejections(),
        feed.audit.Losses(), feed.audit.WatchRatio(), feed.audit.Windows());
    Log(L"status seat=%hs state=%hs depth=%d rev=%d/%d motion=%hs audit=%u pairs=%u skipped=%u ratio=%.3f nodata=%.2f "
        L"best=%hs size=%ux%u frames=%llu fed=%llu busy=%llu yielded=%u generate=%d | %hs | dlssg on=%d status=0x%X "
        L"presented=%u max=%u tagged=%llu",
        live_policy::SeatName(feed.seat), live_policy::FeedStateName(decision.state), capture.depth != nullptr,
        capture.reversedKnown, capture.reversed, live_policy::MotionSourceName(decision.motion), unsigned(feed.audit.State()),
        feed.audit.Pairs(), feed.audit.Skipped(), feed.audit.BestRatio(), feed.audit.NoDataShare(), status.decoding,
        status.width, status.height, static_cast<unsigned long long>(feed.frame), static_cast<unsigned long long>(feed.fed),
        static_cast<unsigned long long>(feed.skippedBusy), feed.yielded, decision.generate, observer, dlssg.on,
        dlssg.statusBits, dlssg.presented, dlssg.maxGenerated, static_cast<unsigned long long>(dlssg.tagged));
    // The camera-motion fill since the last status line (compose::FillReport): frames it ran on, held a fit of their
    // own, took the last one that held instead, were judged against the picture, and were written; per fitted frame
    // the game's vectors read and kept, the kept
    // points' miss and fitted motion; the picture's luma steps against the fit over those against "nothing moved"
    // (below 1.1 turns it on, 1.25 and over off); the share of the output without a vector of the game's, of it
    // filled, and of it left at zero for a light the camera carries.
    const compose::FillReport& fill = feed.fillReport;
    const double fitted = fill.fitted ? double(fill.fitted) : 1.0, texels = fill.texels ? double(fill.texels) : 1.0;
    // Then the share of the output whose own vector disagreed with the camera's motion (with CameraMotion other than
    // "game", or the game's own camera, gamecam.2), of it given the camera's motion, and of it backed by the picture
    // (judged frames). Then what DLSS-G's constants carried as ClipToPrevClip, frames so
    // far (seat_dlssg::Status): the fitted camera (with the fits' mean age in frames), a camera standing still, or
    // standing still because the fit had no inverse.
    Log(L"status camera_fill switch=%d frames=%u fitted=%u held=%u game_camera=%u judged=%u used=%u faded=%u | game vectors %.0f, kept %.0f, "
        L"miss %.2f px, camera motion %.1f px | picture moved/still=%.3f | without vectors %.1f%%, filled %.1f%%, "
        L"carried light %.1f%% (switch=%d, stays put %.1f%%) | camera_motion=%hs/%hs off the camera %.1f%%, replaced %.1f%%, backed %.1f%% | nearest kept %.4f "
        L"| generator camera switch=%d fitted=%llu age=%.1f still=%llu "
        L"refused=%llu | lens fov %.1f deg (%hs), estimate %.1f deg from %llu turns | pose switch=%d steps=%llu at "
        L"(%.2f %.2f %.2f) facing (%.2f %.2f %.2f)", feed.switches.cameraFill, fill.frames, fill.fitted, fill.held,
        fill.game, fill.judged, fill.used, fill.faded, fill.frames ? double(fill.points) / double(fill.frames) : 0.0,
        double(fill.kept) / fitted,
        fill.miss / fitted, fill.motion / fitted, fill.still ? double(fill.moved) / double(fill.still) : 0.0,
        100.0 * double(fill.empty) / texels, 100.0 * double(fill.filled) / texels, 100.0 * double(fill.carried) / texels,
        feed.switches.carriedLight, 100.0 * double(fill.stayed) / texels, live_policy::CameraMotionName(feed.switches.cameraMotion),
        live_policy::CameraMotionName(feed.cameraMotionUsed), 100.0 * double(fill.off) / texels,
        100.0 * double(fill.replaced) / texels, 100.0 * double(fill.backed) / texels, double(fill.nearest), feed.switches.generatorCamera,
        static_cast<unsigned long long>(dlssg.cameraFitted),
        dlssg.cameraFitted ? double(dlssg.cameraAges) / double(dlssg.cameraFitted) : 0.0,
        static_cast<unsigned long long>(dlssg.cameraStill), static_cast<unsigned long long>(dlssg.cameraRefused),
        double(dlssg.lensFovDegrees), dlssg.lensSource ? dlssg.lensSource : "-", double(dlssg.lensEstimateDegrees),
        static_cast<unsigned long long>(dlssg.lensTurns), feed.switches.generatorPose,
        static_cast<unsigned long long>(dlssg.poseSteps), double(dlssg.posePosition[0]), double(dlssg.posePosition[1]),
        double(dlssg.posePosition[2]), double(dlssg.poseForward[0]), double(dlssg.poseForward[1]), double(dlssg.poseForward[2]));
    // floor.1. The picture camera since the last status line: frames it ran on (of the camera-fill line's frames; its
    // fits, places and judgement are that line's), and the switches. Then a Unity game's main camera as the last pass
    // on its main thread left it.
    const unity_screen::Outcome camera = unity_screen::Last();
    Log(L"status floor: picture_only switch=%d picture_camera switch=%d frames=%u of %u ignore depth=%d velocity=%d | unity main "
        L"camera: vectors switch=%d asked=%d flag=%d (%hs) depthTextureMode=%d lens=%hs fov=%.2f deg planes=%.4f..%.1f "
        L"orthographic=%d", feed.switches.pictureOnly, feed.switches.pictureCamera, fill.picture, fill.frames,
        feed.switches.ignoreDepth, feed.switches.ignoreVelocity, feed.switches.unityVectors,
        feed.unityVectorsAsked, camera.vectors, camera.vectorsWhy && *camera.vectorsWhy ? camera.vectorsWhy : "-",
        camera.depthTextureMode, camera.lensKnown ? "read" : "-", double(camera.fovDegrees), double(camera.nearPlane),
        double(camera.farPlane), camera.orthographic);
    // flat2d.1, since the last status line: the frames the picture's layers were looked for on, how many were found, and
    // how much of the picture they moved; then what the scene's depth target was found to hold, and the interface's rule.
    Log(L"status layers: switch=%d frames=%u found=%.1f a frame, %.1f%% of the picture | "
        L"depth target #%llu holds=%hs full=%d most=%.1f%% switch=%d | interface stands switch=%d", feed.switches.pictureLayers, fill.layered,
        fill.layered ? double(fill.layers) / double(fill.layered) : 0.0, 100.0 * double(fill.layerTexels) / texels,
        static_cast<unsigned long long>(feed.depthKey), feed.depthContents.Name(), feed.depthContents.Full(feed.depthKey),
        100.0 * double(feed.depthContents.Most()), feed.switches.depthContents,
        feed.switches.interfaceStands);
    // gamecam.1: the game's camera against its own vectors (live_policy::CameraTrust): trusted now, votes for and against it
    // so far, rounds decided and of them against, frames left out, the frame it rests until, and the last telling frame's
    // share of the vectors off the camera and of those backed by the picture, and (camtrust.1) its world's moved/still.
    const live_policy::CameraTrust& trust = feed.cameraTrust;
    Log(L"status camera_trust trusted=%d for=%llu against=%llu rounds=%u distrusts=%u left_out=%llu rest_until=%llu "
        L"last_off=%.2f last_backed=%.2f last_world=%.2f", trust.Trusted(feed.frame) ? 1 : 0,
        static_cast<unsigned long long>(trust.allFor), static_cast<unsigned long long>(trust.allAgainst), trust.rounds,
        trust.distrusts, static_cast<unsigned long long>(feed.cameraLeftOut), static_cast<unsigned long long>(trust.restUntil),
        trust.lastOff, trust.lastBacked, trust.lastWorld);
    feed.fillReport = compose::FillReport{};
    // OptiScaler's FG input: presents handed over, with generation asked for, and what their camera was.
    if (feed.seat == Seat::eOptiScaler) {
        Log(L"status optiscaler fg input: given=%llu generate=%llu camera fitted=%llu still=%llu age mean=%.1f max=%u "
            L"(limit %u) fov=%.1f (%hs) menu_open=%d d3d11=%d | since last: fitted=%llu solved=%llu, still because "
            L"not_running=%llu no_fit=%llu too_old=%llu other=%llu | unity holds=%llu",
            static_cast<unsigned long long>(feed.optiGiven), static_cast<unsigned long long>(feed.optiGenerated),
            static_cast<unsigned long long>(feed.optiFitted), static_cast<unsigned long long>(feed.optiStill),
            feed.optiAgeCount ? double(feed.optiAgeSum) / double(feed.optiAgeCount) : 0.0, feed.optiAgeMax,
            live_policy::kOptiCameraFitFrames, double(feed.optiFovDegrees), feed.optiFovSource, feed.optiMenuOpen,
            feed.optiD3D11, static_cast<unsigned long long>(feed.optiAgeCount),
            static_cast<unsigned long long>(feed.optiSolved), static_cast<unsigned long long>(feed.optiNotRunning),
            static_cast<unsigned long long>(feed.optiNoFit), static_cast<unsigned long long>(feed.optiTooOld),
            static_cast<unsigned long long>(feed.optiOtherWhy), static_cast<unsigned long long>(feed.unityHolds));
        // optiupscale.1: OptiScaler's upscaler for the feed's DLSS.
        const char* missing = "";
        const live_opti::UpscaleCounts upscales = live_opti::UpscalerCounts();
        Log(L"status optiscaler upscaler: %hs upscaler=%hs ratio=%.3f evaluated=%llu skipped=%llu failed=%llu last_why=%hs scene=%hs",
            live_opti::UpscalerOffered(missing) ? "offered" : missing,
            *live_opti::UpscalerName() ? live_opti::UpscalerName() : "-", feed.optiRatio.Taken(),
            static_cast<unsigned long long>(upscales.evaluated), static_cast<unsigned long long>(upscales.skipped),
            static_cast<unsigned long long>(upscales.failed), *live_opti::UpscalerWhy() ? live_opti::UpscalerWhy() : "-",
            feed.optiD3D11 ? live_opti::SceneWhy() : "-");
        feed.optiAgeSum = feed.optiAgeCount = 0;
        feed.optiAgeMax = 0;
        feed.optiSolved = feed.optiNotRunning = feed.optiNoFit = feed.optiTooOld = feed.optiOtherWhy = 0;
    }
    if (feed.seat != Seat::eDlssg) return;
    if (feed.bridged) {
        char scene[160]{}, redirect[512]{};
        bridge::DescribeScene(scene, std::size(scene));
        live11::DescribeRedirect(redirect, std::size(redirect));
        const unity_screen::Outcome unity = unity_screen::Last();
        Log(L"status scene event: %hs prepared=%llu on_screen=%llu missed_in_a_row=%u%hs | camera buffer asked=%d asks=%u wait=%llu "
            L"last=%hs | %hs", scene, static_cast<unsigned long long>(feed.sceneFrames),
            static_cast<unsigned long long>(feed.sceneShown), feed.sceneGiveUp.Unshown(),
            feed.sceneGiveUp.Off() ? " GIVEN_UP" : feed.sceneGiveUp.Retrying() ? " RETRYING" : "", feed.eventAsked,
            feed.eventAsks, static_cast<unsigned long long>(feed.eventWaitMs),
            unity.eventWhy && *unity.eventWhy ? unity.eventWhy : "-", redirect);
        // The game's view buffer at its anti-aliasing pass (ue4view.1).
        char view[256]{};
        live11::DescribeView(view, std::size(view));
        Log(L"status %hs", view);
        // The game's camera at the scene's depth draws (unityview.1; gamecam.1: any engine).
        char cameraLine[448]{};
        live11::DescribeCamera(cameraLine, std::size(cameraLine));
        Log(L"status %hs", cameraLine);
    } else {
        // gamecam.1: the DirectX 12 observer's.
        char cameraLine[512]{};
        live12::DescribeCamera(cameraLine, std::size(cameraLine));
        Log(L"status %hs", cameraLine);
    }
    Log(L"status dlss_mode=%ls resolution=%hs %ux%u unity=%hs/%hs", live_policy::DlssModeKey(status.dlssMode),
        status.resolutionWhy, status.resolutionWidth, status.resolutionHeight,
        unity_screen::RuntimeName(unity_screen::Detect()), status.unityWhy && *status.unityWhy ? status.unityWhy : "-");
    if (feed.unreal) {
        char cvars[160]{};
        unreal_cvars::Describe(cvars, sizeof(cvars));
        Log(L"status %hs", cvars);
        unreal_cvars::Watch();
    }
    Log(L"status dlss=%hs quality=%hs why=%hs %ux%u -> %ux%u frames=%llu evaluated=%llu refused=%u out_of_vram=%llu switch=%d motion=%hs vectors=%hs (camera_motion_for_dlss=%d) | "
        L"jitter switch=%d on=%d frame=(%.3f,%.3f) mixed=%d stops=%u flip=%d/%d | game_jitter period=%u taa_left_out=%d "
        L"frame=(%.3f,%.3f) as_stored flip=%d/%d (0/0: DLSS told the opposite) | held=%llu (frames without depth or "
        L"vectors a running DLSS rode through)",
        live_policy::DlssStateName(status.dlss), live_policy::DlssQualityName(status.dlssQuality),
        status.dlssWhy && *status.dlssWhy ? status.dlssWhy : "-", status.dlssRenderWidth, status.dlssRenderHeight,
        status.dlssOutputWidth, status.dlssOutputHeight, static_cast<unsigned long long>(status.dlssFrames),
        static_cast<unsigned long long>(dlssg.dlssEvaluated), dlssg.dlssFailures,
        static_cast<unsigned long long>(dlssg.dlssOutOfVram), feed.switches.dlss,
        feed.switches.dlssAnyMotion ? "any" : "proven", live_policy::DlssMotionName(status.dlssMotion),
        feed.switches.dlssCameraMotion, feed.switches.jitter, feed.jitterOn, capture.jitterX, capture.jitterY,
        capture.jitterMixed, feed.dlss.MixedStops(), feed.switches.jitterFlipX, feed.switches.jitterFlipY, capture.gameJitterPeriod,
        capture.taaLeftOut, capture.gameJitterX, capture.gameJitterY, feed.switches.gameJitterFlipX, feed.switches.gameJitterFlipY,
        static_cast<unsigned long long>(feed.dlss.Holds()));
    // mipbias.1: the bias, why, and what the observer did with the game's samplers.
    {
        char mip[448]{}, setting[16]{}, wanted[16]{};
        if (Observes11(feed)) live11::DescribeMipBias(mip, std::size(mip));
        else live12::DescribeMipBias(mip, std::size(mip));
        mip_bias::SettingText(status.mipBiasSetting, setting, sizeof(setting));
        mip_bias::CentiText(status.mipBiasWanted, wanted, sizeof(wanted));
        Log(L"status %hs why=%hs wanted=%hs setting=%hs", mip, status.mipBiasWhy && *status.mipBiasWhy ? status.mipBiasWhy : "-", wanted,
            setting);
    }
    // V1.8 game inputs: the game's calls the tap read (per runtime), those taken here and DLSS run in their place, the
    // last reason one was not taken, and a frame generation of the game's taken over.
    if (Config().gameInputs) {
        const game_inputs::Status tap = game_inputs::Snapshot();
        using game_inputs::Runtime;
        const auto calls = [&](Runtime runtime) { return static_cast<unsigned long long>(tap.calls[uint32_t(runtime)]); };
        Log(L"status game_inputs input=%hs calls=%llu (last frame %u) replaced=%llu refused=%hs dlss_switch=%d camera_switch=%d upside_down=%hs | tap "
            L"hooked=%u fsr=%llu fsr2=%llu fsr3.0=%llu xess=%llu xess_d3d11=%llu dlss=%llu fsr_fg=%llu xefg=%llu replaced=%llu "
            L"unread=%llu taken_over=%u (%hs) game_fsr_fg=%d | taken fg frames=%llu on=%d",
            game_inputs::RuntimeName(Runtime(capture.gameInput)), static_cast<unsigned long long>(feed.gameCalls), feed.gameCallsLastFrame,
            static_cast<unsigned long long>(feed.gameReplaced), *feed.gameRefused ? feed.gameRefused : "-", feed.switches.gameDlss,
            feed.switches.gameCamera, live_policy::FlipName(feed.switches.gameUpsideDown), tap.hooked, calls(Runtime::eFsr),
            calls(Runtime::eFsr2), calls(Runtime::eFsr3), calls(Runtime::eXess), calls(Runtime::eXess11), calls(Runtime::eDlss),
            calls(Runtime::eFsrFg), calls(Runtime::eXefg), static_cast<unsigned long long>(tap.replaced),
            static_cast<unsigned long long>(tap.refused), tap.takenOver, tap.takeoverWhy && *tap.takeoverWhy ? tap.takeoverWhy : "-",
            tap.gameFrameGeneration, static_cast<unsigned long long>(feed.gameFgFrames), feed.gameFgOn);
    }
}

// discovery.1: what the feed measured, for the report's fact lines (scene_feed/discovery.h). About once a second.
void DiscoveryLocked(Feed& feed, const live_policy::FeedDecision& decision, const SceneCapture& capture, const Status& status) noexcept
{
    discovery::Facts f;
    f.state = live_policy::FeedStateName(decision.state);
    f.seat = live_policy::SeatName(feed.seat);
    f.bridged = feed.bridged;
    f.frames = feed.frame;
    f.fed = feed.fed;
    f.depth = status.depth;
    f.depthEmpty = status.depthEmpty;
    f.depthWidth = capture.depthWidth;
    f.depthHeight = capture.depthHeight;
    f.depthFormat = uint32_t(capture.depthRead);
    f.depthDraws = capture.depthDraws;
    f.depthTargets = capture.depthTargets;
    f.reversedKnown = capture.reversedKnown;
    f.reversed = capture.reversed;
    f.rowsMirrored = feed.flip.flipped;
    f.rowsOnWordOf = live_policy::FlipSourceName(feed.flip.source);
    f.edges = live_policy::OrientName(feed.orientation.Verdict());
    f.velocityFormat = uint32_t(capture.velocityFormat);
    f.velocityWidth = capture.velocityWidth;
    f.velocityHeight = capture.velocityHeight;
    f.velocityDraws = capture.velocityDraws;
    f.velocityCandidates = capture.velocityCandidates;
    f.audit = live_policy::AuditStateName(feed.audit.State());
    f.auditPairs = feed.audit.Pairs();
    f.rejections = feed.audit.Rejections();
    f.losses = feed.audit.Losses();
    f.noData = feed.audit.NoDataShare();
    if (feed.hypothesisCount) {
        // The leading reading and the one closest behind it: how far apart two readings are says how sure the audit is.
        const uint32_t best = feed.audit.Best() < feed.hypothesisCount ? feed.audit.Best() : 0;
        f.bestRatio = feed.audit.Ratio(best);
        live_policy::DescribeHypothesis(feed.hypotheses[best], f.best, std::size(f.best));
        uint32_t second = best;
        for (uint32_t i = 0; i < feed.hypothesisCount; ++i)
            if (i != best && (second == best || feed.audit.Ratio(i) < feed.audit.Ratio(second))) second = i;
        if (second != best) {
            f.runnerUpRatio = feed.audit.Ratio(second);
            live_policy::DescribeHypothesis(feed.hypotheses[second], f.runnerUp, std::size(f.runnerUp));
        }
    }
    f.motion = live_policy::MotionSourceName(status.motion);
    f.gameCamera = capture.gameCameraKnown;
    f.gameCameraFrames = feed.gameCameraFrames;
    const unity_screen::Outcome camera = unity_screen::Last();
    f.unityLens = camera.lensKnown;
    f.unityFov = camera.fovDegrees;
    const seat_dlssg::Status dlssg = feed.seat == Seat::eDlssg ? seat_dlssg::Snapshot() : seat_dlssg::Status{};
    f.generatorLens = dlssg.lensSource ? dlssg.lensSource : "";
    f.generatorFov = dlssg.lensFovDegrees;
    f.pictureFits = dlssg.cameraFitted;
    f.gameJitterPeriod = capture.gameJitterPeriod;
    f.taaLeftOut = capture.taaLeftOut;
    f.taaKept = capture.taaKept;
    f.unreal = feed.unreal;
    f.taaOffered = feed.taaOffered;
    f.taaTaken = feed.taaTaken;
    f.taaRefused = feed.taaRefused;
    f.sceneFrames = feed.sceneFrames;
    f.sceneShown = feed.sceneShown;
    f.sceneGivenUp = feed.sceneGiveUp.Off();
    f.dlss = live_policy::DlssStateName(status.dlss);
    f.dlssQuality = live_policy::DlssQualityName(status.dlssQuality);
    f.dlssWhy = status.dlssWhy;
    f.dlssFrames = status.dlssFrames;
    f.resolutionWhy = status.resolutionWhy;
    f.unityRuntime = unity_screen::RuntimeName(unity_screen::Detect());
    f.fromsoftware = *fromsoft_screen::LastWhy() != '\0';   // the engine was asked about at least once
    f.dlssgOn = dlssg.on;
    f.dlssgStatus = dlssg.statusBits;
    f.dlssgPresented = dlssg.presented;
    f.dlssgMax = dlssg.maxGenerated;
    if (feed.vulkan) vulkan_front::Describe(f.observer, std::size(f.observer));
    else if (feed.bridged) bridge::Describe(f.observer, std::size(f.observer));
    else live12::Describe(f.observer, std::size(f.observer));
    discovery::UpdateFacts(f);
}

// ---------------------------------------------------------------- DLSS Super Resolution / DLAA
// The switches that may change while the game runs: the menu writes them and a tester edits them. The settings file
// is looked at about once a second and read again only when it was written.
void RefreshSwitchesLocked(Feed& feed) noexcept
{
    const uint64_t now = GetTickCount64();
    if (feed.switchesMs && now - feed.switchesMs < kSwitchesMs) return;
    feed.switchesMs = now ? now : 1;
    try {
        const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return;
        if (feed.switchesRead && CompareFileTime(&data.ftLastWriteTime, &feed.switchesWritten) == 0) return;
        feed.switchesWritten = data.ftLastWriteTime;
        feed.switchesRead = true;
        const live_policy::Settings read = ReadSettings();
        live_policy::Settings& held = feed.switches;
        if (read.frameGeneration != held.frameGeneration)
            Log(L"switches read again (frame generation): frame_generation=%d", read.frameGeneration);
        held.frameGeneration = read.frameGeneration;
        if (read.dlss == held.dlss && read.dlssAnyMotion == held.dlssAnyMotion && read.dlssCameraMotion == held.dlssCameraMotion
            && read.jitter == held.jitter
            && read.jitterFlipX == held.jitterFlipX && read.jitterFlipY == held.jitterFlipY && read.flip == held.flip
            && read.dlssMode == held.dlssMode && read.namedDlssMode == held.namedDlssMode && read.optiDlssMode == held.optiDlssMode
            && read.gameMotionBlur == held.gameMotionBlur && read.gameTaa == held.gameTaa && read.gameSpeed == held.gameSpeed
            && read.gameJitterFlipX == held.gameJitterFlipX && read.gameJitterFlipY == held.gameJitterFlipY
            && read.cameraFill == held.cameraFill && read.carriedLight == held.carriedLight
            && read.generatorCamera == held.generatorCamera && read.cameraMotion == held.cameraMotion
            && read.generatorFov == held.generatorFov && read.generatorPose == held.generatorPose
            && read.unrealView == held.unrealView && read.cameraRead == held.cameraRead && read.pictureOnly == held.pictureOnly
            && read.pictureCamera == held.pictureCamera && read.unityVectors == held.unityVectors
            && read.pictureLayers == held.pictureLayers && read.depthContents == held.depthContents
            && read.interfaceStands == held.interfaceStands
            && read.ignoreDepth == held.ignoreDepth && read.ignoreVelocity == held.ignoreVelocity
            && read.gameDlss == held.gameDlss && read.gameCamera == held.gameCamera && read.gameUpsideDown == held.gameUpsideDown
            && read.layerView == held.layerView && read.layerViewOpacity == held.layerViewOpacity
            && read.layerViewHudless == held.layerViewHudless && read.mipBias == held.mipBias)
            return;
        if (read.mipBias != held.mipBias) {
            char was[16]{}, now[16]{};
            mip_bias::SettingText(held.mipBias, was, sizeof(was));
            mip_bias::SettingText(read.mipBias, now, sizeof(now));
            Log(L"switches read again (mip bias): mip_bias=%hs (was %hs)", now, was);
        }
        held.mipBias = read.mipBias;
        if (read.layerView != held.layerView || read.layerViewOpacity != held.layerViewOpacity
            || read.layerViewHudless != held.layerViewHudless)
            Log(L"switches read again (layer view): view=%ls opacity=%u%% hudless_for_dlssg=%d", live_policy::LayerViewKey(read.layerView),
                read.layerViewOpacity, read.layerViewHudless);
        held.layerView = read.layerView;
        held.layerViewOpacity = read.layerViewOpacity;
        held.layerViewHudless = read.layerViewHudless;
        held.gameDlss = read.gameDlss;
        held.gameCamera = read.gameCamera;
        held.gameUpsideDown = read.gameUpsideDown;
        Log(L"switches read again (game inputs): game_dlss=%d game_input_camera=%d game_input_upside_down=%hs", held.gameDlss,
            held.gameCamera, live_policy::FlipName(held.gameUpsideDown));
        held.dlss = read.dlss;
        held.dlssAnyMotion = read.dlssAnyMotion;
        held.dlssCameraMotion = read.dlssCameraMotion;
        held.jitter = read.jitter;
        held.jitterFlipX = read.jitterFlipX;
        held.jitterFlipY = read.jitterFlipY;
        held.flip = read.flip;
        held.dlssMode = read.dlssMode;
        held.namedDlssMode = read.namedDlssMode;
        held.optiDlssMode = read.optiDlssMode;
        held.gameMotionBlur = read.gameMotionBlur;
        held.gameTaa = read.gameTaa;
        held.gameSpeed = read.gameSpeed;
        held.gameJitterFlipX = read.gameJitterFlipX;
        held.gameJitterFlipY = read.gameJitterFlipY;
        held.cameraFill = read.cameraFill;
        held.carriedLight = read.carriedLight;
        held.generatorCamera = read.generatorCamera;
        held.cameraMotion = read.cameraMotion;
        held.generatorFov = read.generatorFov;
        held.generatorPose = read.generatorPose;
        held.unrealView = read.unrealView;
        held.cameraRead = read.cameraRead;
        held.pictureOnly = read.pictureOnly;
        held.pictureCamera = read.pictureCamera;
        held.pictureLayers = read.pictureLayers;
        held.depthContents = read.depthContents;
        held.interfaceStands = read.interfaceStands;
        held.unityVectors = read.unityVectors;
        held.ignoreDepth = read.ignoreDepth;
        held.ignoreVelocity = read.ignoreVelocity;
        Log(L"switches read again: dlss=%d motion=%hs camera_motion_for_dlss=%d jitter=%d flip=%d/%d scene_flip=%hs dlss_mode=%ls game_motion_blur=%hs "
            L"game_taa=%hs game_jitter_flip=%d/%d camera_fill=%d carried_light=%d generator_camera=%d camera_motion=%hs "
            L"generator_fov=%.1f (below 0 auto, 0 stand-in) generator_pose=%d unreal_view=%d camera_read=%d picture_only=%d "
            L"picture_camera=%d unity_vectors=%d ignore_depth=%d ignore_velocity=%d picture_layers=%d depth_contents=%d "
            L"interface_stands=%d", held.dlss,
            held.dlssAnyMotion ? "any" : "proven", held.dlssCameraMotion, held.jitter, held.jitterFlipX, held.jitterFlipY,
            live_policy::FlipName(held.flip),
            live_policy::DlssModeKey(held.dlssMode), held.gameMotionBlur ? "kept" : "left_out",
            held.gameTaa ? "kept" : "left_out_while_dlss_runs", held.gameJitterFlipX, held.gameJitterFlipY, held.cameraFill,
            held.carriedLight, held.generatorCamera, live_policy::CameraMotionName(held.cameraMotion),
            held.generatorFov > 0.0f ? double(held.generatorFov) * 180.0 / 3.14159265358979323846 : double(held.generatorFov),
            held.generatorPose, held.unrealView, held.cameraRead, held.pictureOnly, held.pictureCamera, held.unityVectors, held.ignoreDepth,
            held.ignoreVelocity, held.pictureLayers, held.depthContents, held.interfaceStands);
    } catch (...) {}
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

// An image DLSS can read as it is: a typed format whose view returns the stored values. R11G11B10_FLOAT is what a
// game's anti-aliasing pass often reads (d3d12taa.1).
bool DlssReads(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        return true;
    default:
        return false;
    }
}

// An image of scene-referred values (a float format): DLSS is told it is HDR.
bool SceneReferred(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R11G11B10_FLOAT;
}

// The format DLSS writes for a back buffer of `format`. DLSS writes through an unordered-access view: where the back
// buffer's format allows one the output has that format and is copied over; a B8G8R8A8 back buffer cannot have one,
// so its output is R8G8B8A8 and is drawn over (a copy does not convert between the two). UNKNOWN: no way.
DXGI_FORMAT DlssOutputFormatLocked(Feed& feed, DXGI_FORMAT format) noexcept
{
    if (format == feed.dlssAskedFormat) return feed.dlssAnswerFormat;
    const auto writable = [&](DXGI_FORMAT candidate) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        support.Format = candidate;
        return SUCCEEDED(feed.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
            && (support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D)
            && (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW);
    };
    DXGI_FORMAT answer = DXGI_FORMAT_UNKNOWN;
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:   // a game's anti-aliasing output (d3d12taa.1)
        if (writable(format)) answer = format;
        break;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM:
        if (writable(DXGI_FORMAT_R8G8B8A8_UNORM)) answer = DXGI_FORMAT_R8G8B8A8_UNORM;
        break;
    default:
        break;
    }
    feed.dlssAskedFormat = format;
    feed.dlssAnswerFormat = answer;
    Log(L"DLSS output for a format %u back buffer: format %u (%hs)", unsigned(format), unsigned(answer),
        answer == DXGI_FORMAT_UNKNOWN ? "none: DLSS stays off" : answer == format ? "copied over" : "drawn over");
    return answer;
}

bool EnsureDlssOutputLocked(Feed& feed, DXGI_FORMAT format, uint32_t width, uint32_t height) noexcept
{
    if (feed.dlssOutput && feed.dlssOutputFormat == format && feed.dlssOutputWidth == width && feed.dlssOutputHeight == height)
        return true;
    // Lists that read the texture this one replaces have to be through with it.
    if (feed.dlssOutput && !DrainLocked(feed)) return false;
    feed.dlssOutput.Reset();
    feed.showView = nullptr;   // MFG Unlock: the next texture can get this one's address, and its descriptor would stay the old one's
    feed.dlssOutputWidth = feed.dlssOutputHeight = 0;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const HRESULT hr = feed.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&feed.dlssOutput));
    if (FAILED(hr) || !feed.dlssOutput) {
        feed.dlssOutput.Reset();
        Log(L"DLSS output texture %ux%u format %u was not created: 0x%08X", width, height, unsigned(format), unsigned(hr));
        return false;
    }
    feed.dlssOutput->SetName(L"RTXMFG SceneFeed DLSS output");
    feed.dlssOutputFormat = format;
    feed.dlssOutputWidth = width;
    feed.dlssOutputHeight = height;
    Log(L"DLSS output texture %ux%u format %u", width, height, unsigned(format));
    return true;
}

bool EnsureShowLocked(Feed& feed, DXGI_FORMAT targetFormat, bool decode = false) noexcept
{
    if (feed.showFailed) return false;
    if (feed.showPipeline && feed.showFormat == targetFormat && feed.showDecodes == decode) return true;
    const auto fail = [&](const char* step, HRESULT hr) {
        feed.showFailed = true;
        Log(L"DLSS output cannot be drawn into a format %u back buffer: %hs 0x%08X", unsigned(targetFormat), step, unsigned(hr));
        return false;
    };
    ID3D12Device* const device = feed.device.Get();
    if (!feed.showRoot || !feed.showViews || !feed.showTargets) {
        using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        const HMODULE d3d12 = single_module::LoadSystemModule(L"d3d12.dll");
        const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        if (!serialize) return fail("root_serializer_unavailable", E_NOINTERFACE);

        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable.NumDescriptorRanges = 1;
        parameter.DescriptorTable.pDescriptorRanges = &range;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rootDesc{};
        rootDesc.NumParameters = 1;
        rootDesc.pParameters = &parameter;
        ComPtr<ID3DBlob> blob;
        HRESULT hr = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
        if (FAILED(hr) || !blob) return fail("root_signature", hr);
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
            IID_PPV_ARGS(feed.showRoot.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return fail("root_signature_object", hr);

        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.NumDescriptors = 1;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(feed.showViews.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return fail("view_heap", hr);
        feed.showView = nullptr;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hr = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(feed.showTargets.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) return fail("target_heap", hr);
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = feed.showRoot.Get();
    desc.VS = dxbc::ShowVS;
    desc.PS = decode ? dxbc::ShowDecodedPS : dxbc::ShowPS;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = targetFormat;
    desc.SampleDesc.Count = 1;
    // A pipeline for another format may still be on a list the GPU has not finished.
    if (feed.showPipeline && !DrainLocked(feed)) return false;
    const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(feed.showPipeline.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !feed.showPipeline) return fail("pipeline", hr);
    feed.showFormat = targetFormat;
    feed.showDecodes = decode;
    return true;
}

// DLSS's image into the back buffer, on `list` (the feed's, or the game's at its anti-aliasing pass, d3d12taa.1) after
// the evaluation; both are left in the states they were in (the back buffer's: `found`). `draw`: the formats differ
// (EnsureShowLocked succeeded for the back buffer's; the feed's list only).
void ShowDlssLocked(Feed& feed, ID3D12GraphicsCommandList* list, ID3D12Resource* backBuffer, D3D12_RESOURCE_STATES found, uint32_t width,
    uint32_t height, bool draw) noexcept
{
    ID3D12Resource* const output = feed.dlssOutput.Get();
    const D3D12_RESOURCE_STATES read = draw ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
    const D3D12_RESOURCE_STATES written = draw ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COPY_DEST;
    // The game's anti-aliasing output may have mips: only its first is known to be in `found`, and only it is written.
    const bool game = list != feed.list.Get();
    D3D12_RESOURCE_BARRIER barriers[2] = {
        Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read),
        Transition(backBuffer, found, written),
    };
    if (game) barriers[1].Transition.Subresource = 0;
    list->ResourceBarrier(2, barriers);
    if (!draw && game) {
        D3D12_TEXTURE_COPY_LOCATION destination{}, source{};
        destination.pResource = backBuffer;
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;
        source.pResource = output;
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = 0;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    } else if (!draw) list->CopyResource(backBuffer, output);
    else {
        if (feed.showView != output) {
            // Written only for a new texture, which EnsureDlssOutputLocked made after the queue had drained.
            feed.device->CreateShaderResourceView(output, nullptr, feed.showViews->GetCPUDescriptorHandleForHeapStart());
            feed.showView = output;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE target = feed.showTargets->GetCPUDescriptorHandleForHeapStart();
        feed.device->CreateRenderTargetView(backBuffer, nullptr, target);
        ID3D12DescriptorHeap* const heaps[] = { feed.showViews.Get() };
        const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f };
        const D3D12_RECT scissor = { 0, 0, LONG(width), LONG(height) };
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(feed.showRoot.Get());
        list->SetPipelineState(feed.showPipeline.Get());
        list->SetGraphicsRootDescriptorTable(0, feed.showViews->GetGPUDescriptorHandleForHeapStart());
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(1, &target, FALSE, nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
    }
    barriers[0] = Transition(output, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barriers[1] = Transition(backBuffer, written, found);
    if (game) barriers[1].Transition.Subresource = 0;
    list->ResourceBarrier(2, barriers);
}

// DLSS for this frame, after the composer and before the seat's BeforePresent. `backBuffer` is in PRESENT and holds
// the frame as the game (or the bridge) finished it; `image` is the game's own smaller image when a bridged game is
// being upscaled. Sets `frame`'s jitter and reset. When it ran, the back buffer holds its image once the list ran.
// d3d12taa.1: at a DirectX 12 game's anti-aliasing pass `list` is the game's, `backBuffer` the pass's output in
// `targetState` (UNORDERED_ACCESS), and `targetView` the typed format the pass writes it with; nothing is drawn there.
// The frame's sub-pixel jitter as DLSS is told it: how the picture moved, in its pixels (+X right, +Y down), from the
// offset its depth and picture were drawn with. False (x = y = 0): the frame was not jittered.
// The game's own anti-aliasing left out: DLSS takes its place with the offset the game drew this frame with (the
// observer leaves the pass out only when it knows it), turned the same way for an upside-down scene. DLSS is told
// how the picture moved, as with ours (the viewport moved by +x, +y). The game's stored offset moves its camera's
// view, and so the picture the other way: Unity's moves the projection's window by it, its anti-aliasing reads at
// uv - offset to undo it, and its texture rows run the way its uv do (alpha.10 in Subnautica: +0.15, +0.4 stored
// is the picture moved -0.15, -0.4). GameJitterFlipX/Y turn an axis back for an engine that stores it the other way.
// Unreal Engine 4 stores the picture's own offset (TemporalJitterPixels: its projection moves the picture by +x, +y
// pixels, y down), so its offset is told as stored (alpha.29).
// V1.8 game inputs: the jitter the game gave its upscaler or frame generator, which DLSS takes as those do (the
// APIs share DLSS's convention); GameJitterFlipX/Y turn an axis for a game that turns out otherwise. The game's
// own offset is in use: the feed adds none.
// The capture's jitter describes the depth it holds, so ours counts only with this frame's own depth. A scene drawn
// upside down was moved the other way in the picture: the composer turned its depth over, and the offset's Y turns
// with it. gameinputs.6: the composer takes the same value (compose::Inputs::jitterStep), so the picture camera and
// every comparison with the picture before see the jitter DLSS is told.
bool FrameJitterLocked(const Feed& feed, const SceneCapture& capture, float& x, float& y) noexcept
{
    const live_policy::Settings& switches = feed.switches;
    x = y = 0.0f;
    if (capture.jitterDeclared) {
        x = switches.gameJitterFlipX ? -capture.gameJitterX : capture.gameJitterX;
        y = switches.gameJitterFlipY ? -capture.gameJitterY : capture.gameJitterY;
        return true;
    }
    if (capture.taaLeftOut) {
        const bool asStored = feed.unreal;
        x = switches.gameJitterFlipX != asStored ? capture.gameJitterX : -capture.gameJitterX;
        y = (switches.gameJitterFlipY != asStored) != feed.flip.flipped ? capture.gameJitterY : -capture.gameJitterY;
        return true;
    }
    if (capture.depthFresh && capture.jittered && !capture.jitterMixed) {
        x = switches.jitterFlipX ? -capture.jitterX : capture.jitterX;
        y = switches.jitterFlipY != feed.flip.flipped ? -capture.jitterY : capture.jitterY;
        return true;
    }
    return false;
}

DlssOutcome RunDlssLocked(Feed& feed, const SceneCapture& capture, bool composed, FeedFrame& frame, ID3D12Resource* backBuffer,
    const SceneColor* image, ID3D12GraphicsCommandList* list = nullptr, D3D12_RESOURCE_STATES targetState = D3D12_RESOURCE_STATE_PRESENT,
    DXGI_FORMAT targetView = DXGI_FORMAT_UNKNOWN) noexcept
{
    DlssOutcome out;
    const live_policy::Settings& switches = feed.switches;
    // optiupscale.1: on OptiScaler's route its upscaler takes the seat's place (whatever it is set to: DLSS, FSR, XeSS).
    const bool opti = OptiUpscales(feed);
    const bool seat = feed.seat == Seat::eDlssg || opti;
    const char* optiMissing = "";
    if (feed.seat == Seat::eOptiScaler && !opti) live_opti::UpscalerOffered(optiMissing);
    ID3D12GraphicsCommandList* const recording = list ? list : feed.list.Get();
    D3D12_RESOURCE_DESC target{};
    if (backBuffer) target = backBuffer->GetDesc();
    out.outputWidth = uint32_t(target.Width);
    out.outputHeight = target.Height;
    out.renderWidth = image ? image->width : out.outputWidth;
    out.renderHeight = image ? image->height : out.outputHeight;
    const DXGI_FORMAT inputFormat = image ? image->format : target.Format;
    const bool sceneReferred = SceneReferred(inputFormat) && !(image && image->display);   // gameprofile.4: SceneColor::display

    live_policy::DlssInputs in;
    const char* unavailable = "";
    in.asked = switches.dlss && seat && backBuffer != nullptr;
    in.ready = in.asked && feed.dlssRefused < kDlssRefusals
        && (opti ? live_opti::UpscalerOffered(unavailable) : seat_dlssg::DlssAvailable(unavailable));
    // This frame's own depth and vectors: a copy kept from an earlier frame does not describe this image.
    in.depth = composed && frame.sceneDepth && capture.depthFresh;
    // The game's proven vectors; else, in a game that draws none DLSS could use, the picture camera's (gameinputs.6).
    out.motion = live_policy::DlssMotionFor(composed, frame.sceneMotion && capture.velocityFresh, frame.pictureFit,
        switches.dlssCameraMotion, switches.dlssAnyMotion);
    in.motion = out.motion != live_policy::DlssMotion::eNone;
    feed.dlssMotion = out.motion;
    if (out.motion == live_policy::DlssMotion::ePicture) feed.pictureDlssFrame = feed.frame ? feed.frame : 1;
    in.mixedJitter = capture.jitterMixed;
    // Never on top of the game's own anti-aliasing (alpha.32), unless the switch keeps that on.
    in.taaKept = capture.taaKept && !switches.gameTaa && !feed.keptTaa.over;
    in.feedWidth = frame.width;
    in.feedHeight = frame.height;
    in.inputWidth = out.renderWidth;
    in.inputHeight = out.renderHeight;
    in.outputWidth = out.outputWidth;
    in.outputHeight = out.outputHeight;
    const DXGI_FORMAT outputFormat = in.ready
        ? DlssOutputFormatLocked(feed, targetView != DXGI_FORMAT_UNKNOWN ? targetView : target.Format) : DXGI_FORMAT_UNKNOWN;
    in.formatOk = outputFormat != DXGI_FORMAT_UNKNOWN && DlssReads(inputFormat);
    if (in.ready && in.formatOk && !opti) {
        const bool hdr = sceneReferred;
        const auto nominal = live_policy::DlssQualityFor(in.inputWidth, in.inputHeight, in.outputWidth, in.outputHeight);
        const bool useRange = feed.renderRange.Contains(in.inputWidth, in.inputHeight)
            && nominal != live_policy::DlssQuality::eDlaa && feed.rangeQuality != live_policy::DlssQuality::eDlaa;
        if (feed.rangeWidth != in.outputWidth || feed.rangeHeight != in.outputHeight || feed.rangeHdr != hdr
            || (!useRange && feed.rangeQuality != nominal)) {
            feed.rangeWidth = in.outputWidth;
            feed.rangeHeight = in.outputHeight;
            feed.rangeHdr = hdr;
            feed.rangeQuality = nominal;
            feed.renderRange = seat_dlssg::RenderLimits(nominal, in.outputWidth, in.outputHeight, hdr);
        }
        in.range = feed.renderRange;
        in.rangeQuality = feed.rangeQuality;
    }
    out.step = feed.dlss.Update(in);
    // unrealup.1: at the present, on a frame whose anti-aliasing pass DLSS did not get (TaaEventLocked says when it did).
    if (feed.unreal && !Observes11(feed) && !list) {
        const bool atSceneSize = live_policy::TaaAtSceneSize(capture.taaWidth, capture.taaHeight, capture.taaOutputWidth,
            capture.taaOutputHeight, feed.width, feed.height);
        feed.unrealUpsample.Frame(capture.depthFresh, atSceneSize);
        if (atSceneSize) feed.taa12SceneWidth = capture.taaWidth;
    }
    // indiefix.2: on DirectX 11 as well (How To Fish: a pass that never proved to lead to the screen held DLSS for good).
    if (capture.taaLeftOut) {
        if (Observes11(feed)) feed.keptTaa.Taken();
    } else if (Observes11(feed) && !capture.taaKept) {
        feed.keptTaa.Unseen();
    } else if (feed.keptTaa.Update(in.taaKept && !strcmp(out.step.why, "game_taa_kept"), capture.depthWidth, capture.depthHeight))
        Log(L"the game's anti-aliasing pass: %hs", feed.keptTaa.over
            ? "found in every frame and never taken: DLSS runs on the finished picture instead, until the pass is taken or the scene's size changes"
            : "the scene's size changed: DLSS waits for the pass again");
    if (out.step.state == live_policy::DlssState::eOff && switches.dlss && !seat)
        out.step.why = optiMissing && *optiMissing ? optiMissing : "seat";
    else if (out.step.state == live_policy::DlssState::eUnavailable)
        out.step.why = feed.dlssRefused >= kDlssRefusals ? "refused" : unavailable && *unavailable ? unavailable : out.step.why;

    // The frame's jitter as its depth was really drawn, for the seat's constants (DLSS-G reads them as well).
    float jitterX = 0.0f, jitterY = 0.0f;
    if (FrameJitterLocked(feed, capture, jitterX, jitterY)) {
        frame.jitterX = jitterX;
        frame.jitterY = jitterY;
    }
    feed.gameJitterInUse = capture.taaLeftOut || capture.jitterDeclared;
    frame.reset = out.step.reset || capture.gameReset;

    // Switched off: what the seat holds for DLSS goes once the GPU is through with the last list that used it.
    if (out.step.state == live_policy::DlssState::eOff && feed.dlssHeld && d3d12_fence::Reached(feed.fence->GetCompletedValue(), feed.dlssFence)) {
        ReleaseDlssLocked(feed);
        feed.dlssHeld = false;
        feed.dlssOutput.Reset();
        feed.dlssOutputWidth = feed.dlssOutputHeight = 0;
        feed.showView = nullptr;
    }
    if (!out.step.evaluate) return out;
    if (out.motion != feed.dlssMotionLogged) {
        feed.dlssMotionLogged = out.motion;
        Log(L"dlss vectors: %hs%hs", live_policy::DlssMotionName(out.motion), out.motion == live_policy::DlssMotion::ePicture
            ? " (the game draws none DLSS could use: the camera's motion solved from the picture, over the game's depth; "
              "what moves of itself gets the camera's motion; DlssCameraMotion=0 turns it off)" : "");
    }

    // A copy takes DLSS's image over where both formats are of one family (a typeless output of the game's included). Out
    // of sRGB it is drawn whatever the formats.
    const bool decode = image && image->decodeOutput;
    const bool draw = decode || !live_policy::CopiesTo(outputFormat, target.Format);
    const char* failed = nullptr;
    if (draw && recording != feed.list.Get()) failed = "output_format";   // nothing is drawn on the game's list
    else if (!EnsureDlssOutputLocked(feed, outputFormat, out.outputWidth, out.outputHeight)) failed = "output_texture";
    else if (draw && !EnsureShowLocked(feed, target.Format, decode)) failed = "output_pipeline";
    else {
        bool evaluated = false, skipped = false;
        if (opti) {
            // optiupscale.1: OptiScaler's upscaler on the same picture and output.
            live_opti::Upscale upscale;
            upscale.color = image ? image->texture : backBuffer;
            upscale.colorState = uint32_t(image ? image->state : targetState);
            upscale.renderWidth = out.renderWidth;
            upscale.renderHeight = out.renderHeight;
            upscale.output = feed.dlssOutput.Get();
            upscale.outputWidth = out.outputWidth;
            upscale.outputHeight = out.outputHeight;
            upscale.quality = out.step.quality;
            upscale.hdr = sceneReferred;
            // optigaps.1: the estimate from the fits where GeneratorFov is auto (FillOptiLocked's).
            upscale.cameraVerticalFov = frame.generatorFov > 0.0f ? frame.generatorFov
                : frame.generatorFov < 0.0f && feed.optiLens.Known() ? float(feed.optiLens.FovY()) : 0.0f;
            upscale.frameTimeMs = float(feed.pace.UsualMs());
            if (feed.ngx) {
                // Only the feed's lists have a known descriptor slot and completion fence.
                static_assert(kLists <= opti_ngx::kSlots);
                OptiUpscale call{};
                const char* why = "";
                if (recording != feed.list.Get() || (image && (image->left || image->top))) why = "unsupported_list_or_origin";
                else if (live_opti::FillUpscale(frame, upscale, recording, call, why)) {
                    if (opti_ngx::Changing(*feed.ngx, call) && (!DrainLocked(feed) || !opti_ngx::Release(*feed.ngx)))
                        why = "release_pending";
                    else {
                        feed.dlssHeld = true;
                        feed.ngxRecorded = true;
                        why = opti_ngx::Evaluate(*feed.ngx, call, feed.listSlot, uint32_t(inputFormat));
                        evaluated = !why;
                    }
                }
                live_opti::NoteNgxResult(why);
            } else {
                const live_opti::Upscaled result = live_opti::RunUpscaler(recording, frame, upscale);
                evaluated = result == live_opti::Upscaled::eEvaluated;
                // OptiScaler held this frame (its upscaler being made or changed): shown without, not a failure.
                skipped = result == live_opti::Upscaled::eSkipped;
            }
        } else {
            seat_dlssg::Upscale upscale;
            upscale.color = image ? image->texture : backBuffer;
            upscale.colorState = uint32_t(image ? image->state : targetState);
            upscale.colorLeft = image ? image->left : 0;
            upscale.colorTop = image ? image->top : 0;
            upscale.renderWidth = out.renderWidth;
            upscale.renderHeight = out.renderHeight;
            upscale.output = feed.dlssOutput.Get();
            upscale.outputWidth = out.outputWidth;
            upscale.outputHeight = out.outputHeight;
            upscale.quality = out.step.quality;
            upscale.hdr = sceneReferred;
            evaluated = seat_dlssg::Evaluate(recording, frame, upscale);
        }
        if (evaluated) {
            ShowDlssLocked(feed, recording, backBuffer, targetState, out.outputWidth, out.outputHeight, draw);
            feed.dlssHeld = true;
            feed.dlssRefused = 0;
            ++feed.dlssFrames;
            out.evaluated = true;
        } else if (skipped) {
            feed.dlssHeld = true;   // an upscaler may have been made already
            feed.dlss.Skipped();
            out.step = {live_policy::DlssState::eWarming, out.step.quality, false, false, "optiscaler_skipped_frame"};
            frame.reset = true;
        } else failed = "evaluate";
    }
    if (failed) {
        feed.dlss.Stop();
        if (feed.dlssRefused < kDlssRefusals && ++feed.dlssRefused == kDlssRefusals)
            Log(L"DLSS failed %u times in a row (%hs): it stays off for this chain", kDlssRefusals, failed);
        out.step = {live_policy::DlssState::eUnsupported, out.step.quality, false, false, failed};
        frame.reset = false;
    }
    return out;
}

// [SceneFeed] DlssMode: the game asked for the picked mode's share of its window (live_policy::PlanResolution),
// and again when it leaves that size, up to kResolutionAsks times per mode and window size. A Unity game is asked
// through its scripting runtime on its main thread (unity_screen.h); any other game keeps the resolution it sets
// itself, and the menu says what to pick there.
void SceneEventLocked(Feed& feed, const live_policy::ResolutionInputs& in) noexcept;
bool UnitySteadyLocked(Feed& feed, uint64_t now, const char* what) noexcept;

void ResolutionLocked(Feed& feed, const DlssOutcome& dlss, const Prepared& prepared) noexcept
{
    live_policy::ResolutionInputs in;
    in.mode = ModeLocked(feed, &in.scale);
    in.bridged = feed.bridged && !feed.vulkan;
    // d3d12dlss.1: the DLSS-G seat's chain presents at its display's size when the game renders smaller.
    // optigaps.1: and OptiScaler's DirectX 12 chain, which the menu's proxy keeps at its display's size the same way.
    in.scaledOutput = (!feed.bridged && feed.seat == Seat::eDlssg && Config().scaleOutput) || (OptiScaledChain(feed) && OptiUpscales(feed));
    in.dlss = feed.switches.dlss && DlssCarried(feed) && dlss.step.state != live_policy::DlssState::eOff
        && dlss.step.state != live_policy::DlssState::eUnavailable;
    RECT client{};
    if (feed.window && GetClientRect(feed.window, &client) && client.right > 0 && client.bottom > 0) {
        in.windowWidth = uint32_t(client.right);
        in.windowHeight = uint32_t(client.bottom);
    }
    // gameprofile.5: Creation Engine renders whole steps of its own only: the mode's nearest size that has the screen's shape.
    if (feed.creation) in.scale = creation_policy::PartScale(live_policy::DlssModeScale(in.mode), in.windowWidth, in.windowHeight);
    in.atWindow = in.windowWidth && dlss.outputWidth == in.windowWidth && dlss.outputHeight == in.windowHeight;
    in.gameWidth = dlss.renderWidth;
    in.gameHeight = dlss.renderHeight;
    const bool unity = unity_screen::Detect() != unity_screen::Runtime::eNone;
    // optiupscale.1: on OptiScaler's DirectX 11 route a Unity game's chain keeps the window's size as behind the bridge
    // (in full screen Unity renders smaller inside it, and the scene event upscales the scene back). Any other game
    // there, and every DirectX 12 game on OptiScaler's route, would shrink OptiScaler's chain with its own: DLAA only.
    // optigaps.1: and so does an Unreal game there (its scene renders smaller inside full-size targets, the TAA event
    // upscales it), and any game OptiScaler keeps the window's size for (OptiOutputAtWindow, the bridge's outputAtWindow).
    if (feed.opti) in.bridged = feed.optiD3D11 && OptiUpscales(feed) && (unity || feed.unreal || OptiOutputAtWindow(feed));
    // fromsoftres.1: FromSoftware's CS engine, asked through its window object's screen settings (fromsoft_screen.h), in
    // full screen and borderless, for the size its chain has now (the game's size).
    const char* fromsoftWhy = "";
    // optigaps.1: on OptiScaler's route where its chain keeps the window's size (in.bridged / in.scaledOutput above).
    const bool chainKept = !feed.opti || in.bridged || in.scaledOutput;
    const bool fromsoft = !unity && chainKept && in.mode != live_policy::DlssMode::eGame && fromsoft_screen::Detect()
        && fromsoft_screen::Askable(dlss.renderWidth, dlss.renderHeight, fromsoftWhy);
    {
        // fromsoftres.2: why the engine found cannot be asked (fromsoftWhy is set only when it was found and looked at).
        static const char* logged = "";
        if (*fromsoftWhy && strcmp(fromsoftWhy, logged)) {
            logged = fromsoftWhy;
            Log(L"dlss mode %ls: the FromSoftware engine cannot be asked now (%hs; the game renders %ux%u)",
                live_policy::DlssModeKey(in.mode), fromsoftWhy, dlss.renderWidth, dlss.renderHeight);
        }
    }
    // fromsoftres.5: back at the player's resolution by the engine's own doing (the window left and taken again in full
    // screen): asked again, not counted among the asks of a game that keeps changing it.
    if (fromsoft && fromsoft_screen::TakeReturned()) feed.resolutionAsks = 0;
    // fromsoftres.5: no DLSS mode wants a size any more: the player's own.
    if (!unity && chainKept && (in.mode == live_policy::DlssMode::eGame || !feed.switches.dlss))
        fromsoft_screen::GiveBack(dlss.renderWidth, dlss.renderHeight);
    // fromsoftres.3: the engine takes only a size its list for the screen mode holds; the mode's size is the listed one
    // nearest it (live_policy::ListedModeSize).
    uint32_t fromsoftListed[2 * scene_feed::fromsoft_policy::kMaxListSizes]{};
    if (fromsoft) {
        in.listedCount = fromsoft_screen::ListedSizes(fromsoftListed, scene_feed::fromsoft_policy::kMaxListSizes);
        in.listed = in.listedCount ? fromsoftListed : nullptr;
    }
    // ue3res.1: Unreal Engine 3, asked through its own SETRES on its main thread (ue3_screen.h), in full screen.
    const char* ue3Why = "";
    const bool ue3 = !unity && !fromsoft && chainKept && in.mode != live_policy::DlssMode::eGame && ue3_screen::Detect()
        && ue3_screen::Askable(feed.window, ue3Why);
    {
        static const char* logged = "";
        if (ue3_screen::Detected() && *ue3Why && strcmp(ue3Why, logged)) {
            logged = ue3Why;
            Log(L"dlss mode %ls: Unreal Engine 3's SETRES cannot be asked now (%hs)", live_policy::DlssModeKey(in.mode), ue3Why);
        }
    }
    in.engine = in.mode != live_policy::DlssMode::eGame && (unity || fromsoft || ue3);
    // A Unity game in borderless keeps its swap chain at the window's size whatever its resolution, so what it renders
    // at shows in its camera's image (the scene event's), else in the size of the scene's depth.
    // An Unreal game renders at the size of the part of its targets the scene fills (its screen percentage), which its
    // depth is cut to (alpha.29); the menu says what to set it to.
    // gameprofile.4: Creation Engine does the same by its own dynamic resolution, and rounds its part as freely.
    in.unreal = (feed.unreal || feed.creation) && in.mode != live_policy::DlssMode::eGame;
    // DirectX 12: only once the percentage is set, which waits for DLSS to take the anti-aliasing pass (UnrealScale).
    in.unrealControl = in.unreal && (feed.creation || (Observes11(feed) ? unreal_cvars::Snapshot().found : feed.unrealScale.on));
    if ((in.engine || in.unreal) && prepared.scene && feed.sceneWidth && feed.sceneHeight) {
        in.gameWidth = feed.sceneWidth;
        in.gameHeight = feed.sceneHeight;
    } else if ((in.engine || in.unreal) && prepared.capture.depth && prepared.capture.depthWidth && prepared.capture.depthHeight) {
        in.gameWidth = prepared.capture.depthWidth;
        in.gameHeight = prepared.capture.depthHeight;
    }
    in.busy = in.engine && ((unity && unity_screen::Busy()) || (ue3 && ue3_screen::Busy()));
    in.askedMode = feed.askedMode;
    in.askedWidth = feed.askedWidth;
    in.askedHeight = feed.askedHeight;
    in.reached = feed.resolutionReached;
    in.asks = feed.resolutionAsks;
    // The picked mode's size only once DLSS can run on it; until the vectors are proven, the window's. A proof of this
    // chain that is being learned again keeps it for a while (floor.2).
    in.ready = feed.hypothesisCount
        ? live_policy::ResolutionReady(feed.switches.dlssAnyMotion, feed.audit.State(), feed.audit.Held(),
            feed.frame > feed.lostFrame ? feed.frame - feed.lostFrame : 0)
        : feed.switches.dlssAnyMotion;
    // DLSS runs on the picture camera's vectors (gameinputs.6): the mode's size is no worse for them than the window's.
    // Held for kRelearnHoldFrames after the last such frame (ue3res.2): the camera's fit lapses for a frame now and then,
    // and the mode's size following it sent the game to its window's size and back every second (XCOM 2, gameinputs.9:
    // waiting_for_motion / game_sets_resolution in turn), which an engine route would have asked for each time.
    in.ready = in.ready || (feed.pictureDlssFrame && feed.frame >= feed.pictureDlssFrame
        && feed.frame - feed.pictureDlssFrame < live_policy::kRelearnHoldFrames);
    // fromsoftres.6: FromSoftware's engine takes about half a second for each size. Once a mode's size was wanted, a loading
    // screen (longer without vectors than the hold above) does not send the game to full size and back.
    if (fromsoft) in.ready = feed.engineReady = feed.engineReady || in.ready;
    // flat2d.3: never without a scene's depth, which DLSS cannot run without. The game would be left at the mode's size
    // with nothing to upscale it.
    in.ready = in.ready && !feed.flat;
    const bool unityScale = unity && feed.optiD3D11 && !feed.unreal && OptiUpscales(feed);
    // urpdirect.1: behind the bridge a URP game is served the same way (live_policy::PlanUrp). A game on the built-in
    // pipeline there keeps its Screen.SetResolution and its scene event: the feed's target only asks which it is.
    const bool urpBridge = unity && feed.bridged && !feed.unreal;
    const auto last = unityScale || urpBridge ? unity_screen::Last() : unity_screen::Outcome{};
    in.urp = (unityScale || urpBridge) && last.urp.identified;
    if (urpBridge) {
        live_policy::OwnScene& own = feed.ownScene;
        const unity_screen::UrpTarget& asked = last.urp.checked;
        uint32_t wantedWidth = 0, wantedHeight = 0;
        const bool verified = in.urp && last.urp.ready && asked.scale > 0.0f && asked.width == in.windowWidth
            && asked.height == in.windowHeight && live_policy::SceneSize(in, asked.scale, wantedWidth, wantedHeight);
        const bool found = own.on, ready = own.Ready();
        own.Update(in.urp && in.dlss && in.engine && in.atWindow, verified, wantedWidth, wantedHeight,
            prepared.capture.depthFresh ? in.gameWidth : 0, prepared.capture.depthFresh ? in.gameHeight : 0, in.windowWidth, in.windowHeight);
        if (own.on && !found)
            Log(L"URP: the game draws its scene at a size of its own (%ux%u where the pipeline's scale %.3f gives %ux%u): its scale is "
                L"left alone", in.gameWidth, in.gameHeight, double(asked.scale), wantedWidth, wantedHeight);
        if (own.Ready() && !ready)
            Log(L"URP: DLSS takes the game's own %ux%u scene where the game stretches it to %ux%u", own.width, own.height,
                in.windowWidth, in.windowHeight);
        if (own.on) {
            in.mode = live_policy::DlssMode::eGame;
            in.scale = 0.0;
        }
    }
    if (feed.optiD3D11 || urpBridge) {
        auto& recovery = feed.scaleRecovery;
        const bool wasBlocked = recovery.blocked;
        const bool missing = prepared.capture.depthFresh
            && (dlss.renderWidth != in.gameWidth || dlss.renderHeight != in.gameHeight);
        recovery.Observe(in, unityScale || in.urp, missing);
        if (recovery.blocked) {
            if (!wasBlocked) {
                Log(L"Unity: no matching scene color for %ux%u depth over %u frames, restoring native size until the mode changes",
                    recovery.width, recovery.height, recovery.misses);
                feed.dlss.Stop();
                compose::ResetHistory();
            }
            in.mode = live_policy::DlssMode::eDlaa;
            in.scale = 0;
        }
        if (urpBridge && feed.ownScene.Ready())
            recovery = {feed.ownScene.width, feed.ownScene.height, in.windowWidth, in.windowHeight};
    }
    feed.resolution = live_policy::PlanResolution(in);
    if (unityScale && last.windowed && !in.urp && in.engine && feed.resolution.width
        && feed.resolution.width < in.windowWidth && !in.busy
        && (in.gameWidth != feed.resolution.width || in.gameHeight != feed.resolution.height)) {
        // Windowed SetResolution changes the desktop window. Keep the native surface and
        // forget the refused request until Unity reports a fullscreen mode.
        feed.resolution.ask = false;
        feed.resolution.why = "asked";
        feed.askedWidth = feed.askedHeight = 0;
    }
    bool reconcile = false;
    if (feed.optiD3D11 || urpBridge) {
        unity_screen::UrpTarget target;
        const live_policy::UrpPlan urp = live_policy::PlanUrp(in, feed.resolution);
        if (urpBridge && urp.ask) {
            // The scale only once the pipeline is known to be URP: until then, and for good in any other game, the target
            // stays the same whatever the mode, so an ask for a resolution on its way is not taken back with it.
            const bool scales = in.urp && urp.scale > 0.0;
            target = {in.windowWidth, in.windowHeight, scales ? float(urp.scale) : 0.0f, scales && Config().unityNativeCanvas, true,
                in.urp && in.dlss && !feed.switches.gameTaa};
        } else if (unityScale && urp.scale > 0.0)
            target = {in.windowWidth, in.windowHeight, float(urp.scale), Config().unityNativeCanvas};
        reconcile = unity_screen::WantUrp(target);
        auto& recovery = feed.scaleRecovery;
        // At startup the depth may already be 1080p because the entire Unity screen is 1080p.
        // Only arm a confirmed URP camera scale after reading back the native Screen independently.
        const bool verified = target.width && target.scale > 0.0f && last.urp.ready && last.urp.checked == target;
        if (in.urp) recovery.owned = verified && target.scale < 1.0f;
        const bool fallback = recovery.width && !recovery.blocked && !feed.sceneGiveUp.Off()
            && (last.scriptable || !feed.eventsSeenMs)
            && (!in.urp || (verified && target.scale < 1.0f) || (urpBridge && feed.ownScene.Ready()));
        live11::SetScaleDraw(fallback ? &OnScaleDraw11 : nullptr, recovery.width, recovery.height, in.urp);
    }
    // optiupscale.1: a Unity game's ask moves the scene event onto its main camera too, which optiinput.6 leaves alone
    // while the game loads, quits or hitches (UnitySteadyLocked); the ask waits for steady presents, uncounted.
    if (feed.resolution.ask && unity && !UnitySteadyLocked(feed, GetTickCount64(), "resolution ask")) {
        feed.resolution.ask = false;
        feed.resolution.why = "unity_unsteady";
    }
    const bool same = feed.askedMode == feed.resolution.mode && feed.askedWidth == feed.resolution.width
        && feed.askedHeight == feed.resolution.height;
    if (!feed.resolution.ask && !strcmp(feed.resolution.why, "at_mode")) {
        // There, asked or not: leaving it later is a reason to ask.
        if (!same) {
            feed.askedMode = feed.resolution.mode;
            feed.askedWidth = feed.resolution.width;
            feed.askedHeight = feed.resolution.height;
            feed.resolutionAsks = 0;
        }
        feed.resolutionReached = true;
    }
    if (feed.resolution.ask) {
        // Counted whether or not it could be made: a game that cannot be asked is not tried every frame.
        if (!same) feed.resolutionAsks = 0;
        ++feed.resolutionAsks;
        feed.resolutionReached = false;
        feed.askedMode = feed.resolution.mode;
        feed.askedWidth = feed.resolution.width;
        feed.askedHeight = feed.resolution.height;
        bool asked = false;
        const char* detail = "";
        if (unity) {
            // The scene event goes on with the same ask: the interface stays at the window's size from the first frame.
            asked = unity_screen::Ask(feed.window, feed.resolution.width, feed.resolution.height, true);
            if (asked) {
                if (feed.optiD3D11 && !in.urp && feed.resolution.width == feed.scaleRecovery.width
                    && feed.resolution.height == feed.scaleRecovery.height) feed.scaleRecovery.owned = true;
                feed.eventAsked = true;
                feed.eventAskMs = GetTickCount64();
                feed.eventsAtAsk = unity_screen::Events();
                ++feed.eventAsks;
            }
            detail = asked ? unity_screen::RuntimeName(unity_screen::Detect()) : unity_screen::Last().why;
        } else if (ue3) {
            // ue3res.1: the engine resizes its viewport and swap chain on its main thread, as its SETRES does.
            asked = ue3_screen::Ask(feed.window, feed.resolution.width, feed.resolution.height);
            detail = asked ? "SETRES" : ue3_screen::LastWhy();
        } else {
            // fromsoftres.1: the engine applies it at its next update, its swap chain included.
            asked = fromsoft_screen::Ask(dlss.renderWidth, dlss.renderHeight, feed.resolution.width, feed.resolution.height,
                detail);
            if (asked) detail = fromsoft_screen::ModeName();
        }
        Log(L"dlss mode %ls%hs: the game renders %ux%u in a %ux%u window; %hs %ux%u (%hs, ask %u of %u)",
            live_policy::DlssModeKey(in.mode), in.ready ? "" : " (the window's size until the motion vectors are proven)",
            in.gameWidth, in.gameHeight, in.windowWidth, in.windowHeight,
            !asked ? "could not ask for" : unity ? "asked Unity for" : ue3 ? "asked Unreal Engine 3 (SETRES) for"
                : "asked the FromSoftware engine for",
            feed.resolution.width, feed.resolution.height, detail && *detail ? detail : "-", feed.resolutionAsks,
            live_policy::kResolutionAsks);
        if (!asked) feed.resolution.why = "ask_failed";
    }
    if (strcmp(feed.resolution.why, feed.resolutionLogged)) {
        if (!feed.resolution.ask)
            Log(L"dlss mode %ls: %hs (game %ux%u, window %ux%u, mode size %ux%u)", live_policy::DlssModeKey(in.mode),
                feed.resolution.why, in.gameWidth, in.gameHeight, in.windowWidth, in.windowHeight, feed.resolution.width,
                feed.resolution.height);
        feed.resolutionLogged = feed.resolution.why;
    }
    SceneEventLocked(feed, in);
    // An at-mode scene or a deferred native Screen resize can need a pass with no scene size change.
    if (reconcile && !unity_screen::Busy() && UnitySteadyLocked(feed, GetTickCount64(), "URP scale"))
        unity_screen::AskCamera(feed.window);
}

// The scene event on the game's main camera (live_policy::PlanSceneEvent): on while the menu's mode is one of DLSS's
// own in a Unity game behind the bridge with the DLSS-G seat, off otherwise. DLSS switched off keeps it on: the
// generator's depth and vectors are taken there too, because by the present Unity has left its depth flat (alpha.15
// in Subnautica, 14 Nov, DLSS switched off: every point the fill kept read the far plane, and the depth had no edge
// left to vote on its way up).
// optiinput.6: whether Unity's main camera may be changed now (live_policy::kUnitySteadyMs of steady presents). A hold
// is logged once, until a change goes out again.
bool UnitySteadyLocked(Feed& feed, uint64_t now, const char* what) noexcept
{
    const uint64_t steady = feed.pace.SteadyMs(now);
    if (steady >= live_policy::kUnitySteadyMs) return true;
    ++feed.unityHolds;
    if (!feed.unityHeld) {
        feed.unityHeld = true;
        Log(L"unity %hs held: the game has presented steadily for %llu ms of the %llu asked (usual frame %.1f ms)", what,
            static_cast<unsigned long long>(steady), static_cast<unsigned long long>(live_policy::kUnitySteadyMs),
            feed.pace.UsualMs());
    }
    return false;
}

void SceneEventLocked(Feed& feed, const live_policy::ResolutionInputs& in) noexcept
{
    const uint64_t now = GetTickCount64();
    const uint64_t events = unity_screen::Events();
    if (events != feed.eventsSeen) {
        feed.eventsSeen = events;
        feed.eventsSeenMs = now;
    }
    live_policy::SceneEventInputs plan;
    // OptiScaler's route: wanted for a Unity game on DirectX 11 whatever the DLSS mode, for the depth and vectors Unity
    // has left flat by the present (and, with OptiScaler's upscaler, for DLSS on the scene alone, optiupscale.1).
    plan.wanted = feed.opti ? feed.optiD3D11 && unity_screen::Detect() != unity_screen::Runtime::eNone && feed.window
                            : in.mode != live_policy::DlssMode::eGame && in.bridged && feed.seat == Seat::eDlssg && in.engine
                                  && feed.window;
    plan.asked = feed.eventAsked;
    if (!plan.wanted && !plan.asked) return;
    plan.busy = unity_screen::Busy();
    plan.nowMs = now;
    plan.lastEventMs = feed.eventsSeenMs;
    plan.lastAskMs = feed.eventAskMs;
    plan.waitMs = feed.eventWaitMs;
    plan.steadyMs = feed.pace.SteadyMs(now);
    // Due but held for steady presents: logged once (UnitySteadyLocked).
    if (plan.steadyMs < live_policy::kUnitySteadyMs && plan.wanted && !plan.busy) {
        live_policy::SceneEventInputs due = plan;
        due.steadyMs = live_policy::kUnitySteadyMs;
        if (live_policy::PlanSceneEvent(due) == live_policy::SceneEventStep::eOn) UnitySteadyLocked(feed, now, "scene event");
    }
    const live_policy::SceneEventStep step = live_policy::PlanSceneEvent(plan);
    if (step == live_policy::SceneEventStep::eNothing) return;
    const bool on = step == live_policy::SceneEventStep::eOn;
    if (!unity_screen::Ask(feed.window, 0, 0, on)) return;
    feed.unityHeld = false;
    if (on) {
        // A repeat that follows an ask which brought no event waits longer before the next one.
        if (feed.eventAsked) feed.eventWaitMs = live_policy::NextSceneWait(feed.eventWaitMs, events != feed.eventsAtAsk);
        Log(L"scene event asked on (ask %u, %llu events so far, next look in %llu ms)", feed.eventAsks + 1,
            static_cast<unsigned long long>(events), static_cast<unsigned long long>(feed.eventWaitMs));
        ++feed.eventAsks;
    } else {
        feed.eventWaitMs = live_policy::kSceneAskMs;
        Log(L"scene event asked off (dlss mode %ls)", live_policy::DlssModeKey(in.mode));
    }
    feed.eventAsked = on;
    feed.eventAskMs = now;
    feed.eventsAtAsk = events;
}

// floor.1: a Unity game's main camera is asked to draw its motion vectors, and tells its lens (unity_screen.h). Asked
// when the feed attaches and when the switch changes, then every few seconds: a scene change brings another main
// camera, and a game still loading has none yet. Any seat, DirectX 11 or 12. The pass touches neither the game's
// legacy resolution nor the scene event. It also reconciles an active URP scale after an asset change.
void UnityCameraLocked(Feed& feed) noexcept
{
    const bool wanted = feed.switches.unityVectors;
    unity_screen::WantVectors(wanted);
    if (!feed.window || unity_screen::Detect() == unity_screen::Runtime::eNone) return;
    const bool changed = wanted != feed.unityVectorsAsked;
    // Switched off, and a pass has taken back what an earlier one added: nothing left to look after.
    if (!wanted && !changed) {
        const auto last = unity_screen::Last();
        if (!last.urp.bridgeActive && !last.untaggedCamera && !last.windowed) return;
    }
    const uint64_t now = GetTickCount64();
    if (!changed && feed.unityCameraMs) {
        const unity_screen::Outcome last = unity_screen::Last();
        if (now - feed.unityCameraMs < (last.vectors && last.lensKnown ? kUnityCameraMs : kUnityCameraRetryMs)) return;
    }
    // optiinput.6: never while the game loads, quits or hitches (live_policy::kUnitySteadyMs).
    if (unity_screen::Busy() || !UnitySteadyLocked(feed, now, "main camera look")) return;
    if (!unity_screen::AskCamera(feed.window)) return;
    feed.unityHeld = false;
    if (changed)
        Log(L"Unity main camera: motion vectors asked %hs ([SceneFeed] UnityVectors=%d); looked at again every %llu ms", wanted ? "on" : "off",
            wanted, static_cast<unsigned long long>(kUnityCameraMs));
    feed.unityVectorsAsked = wanted;
    feed.unityCameraMs = now ? now : 1;
}

// OptiScaler's route without its upscaler: only the scene event of a Unity game (no DLSS, no resolution to ask for).
void SceneEventOptiLocked(Feed& feed) noexcept
{
    live_policy::ResolutionInputs in;
    in.mode = feed.switches.dlssMode;
    in.bridged = false;
    in.engine = unity_screen::Detect() != unity_screen::Runtime::eNone;
    SceneEventLocked(feed, in);
}

// What the observer is to do with the next frame: an offset only behind a DLSS that ran on this one.
void PlanJitterLocked(Feed& feed, const DlssOutcome* dlss) noexcept
{
    // Ours only where the game has none of its own in use (its anti-aliasing left out, DLSS given its offset).
    // V1.8.1: never in a DirectX 12 Unreal game. Where DLSS does not take its anti-aliasing pass, that pass (TAA, or
    // Unreal Engine 5's TSR) has the frame first with an offset of the engine's own, and ours only shakes the picture.
    // gameprofile.6: nor in Creation Engine, which has one wherever it wants one. Its pause menu has none: ours there left
    // the last column and row of the picture wrong on every frame it moved left or up, and the menu's own blur spread them
    // into bright bands that came and went (Fallout 4, 22 Dec 2026).
    // Nor on top of an anti-aliasing pass of the game's that stayed (KeptTaa): it has the game's offset already.
    const bool on = dlss && dlss->evaluated && feed.switches.jitter && feed.dlss.JitterAllowed() && !feed.gameJitterInUse
        && !feed.keptTaa.over && !(feed.unreal && !Observes11(feed)) && !feed.creation;
    feed.jitterNext = {};
    if (on) feed.jitterNext = live_policy::JitterAt(feed.jitterIndex++, live_policy::JitterPhases(dlss->renderWidth, dlss->outputWidth));
    feed.jitterNextOn = on;
    feed.jitterDue = on || feed.jitterOn;
    if (!feed.dlss.JitterAllowed() && !feed.jitterGivenUpLogged) {
        feed.jitterGivenUpLogged = true;
        Log(L"jitter given up for this chain: %u frames arrived drawn with two offsets (the game records a frame while the "
            L"one before is presented). DLSS runs on frames that are not jittered", feed.dlss.MixedStops());
    }
}

// Prepared holds borrowed textures for one particular present. Drop them before resize, a queue switch or
// a missed present. Restore the game's viewport and anti-aliasing until fresh frames establish the feed again.
void BreakHistoryLocked(Feed& feed) noexcept
{
    feed.optiDepth = {};
    feed.screenProbe.Reset();
    feed.prepared = Prepared{};
    feed.resetGenerator = true;
    feed.cameraTurnedFrame = 0;
    feed.optiLens = live_policy::LensEstimate{};
    feed.optiLensLastSet = false;
    feed.optiFovRadians = 0.0f;
    compose::ResetHistory();
    feed.dlss.Stop();
    feed.optiGenerate = live_policy::OptiGenerate{};
    if (feed.jitterOn || feed.jitterDue) SetObserverJitter(feed, 0.0f, 0.0f);
    feed.jitterOn = feed.jitterDue = feed.jitterNextOn = feed.gameJitterInUse = false;
    feed.jitterNext = {};
    if (feed.unreal) unreal_cvars::Want(false, 100.0f);
    creation_screen::Want(0.0f);
    feed.creation = false;
    feed.creationScale = {};
    feed.unrealScale = {};
    feed.unrealUpsample = {};
    if (Observes11(feed)) {
        live11::SetGameEffects(false, false);
        live11::SetTaaEvent(false);
        live11::SetCameraOffset(nullptr);
        live11::SetWholeParts(0, 0);
        live11::SetScaleDraw(nullptr);
    } else {
        live12::SetGameEffects(false, false);
        live12::SetTaaEvent(false);
    }
}

// The next recording of the feed's own, open. False: its allocator is still in use.
bool OpenListLocked(Feed& feed) noexcept
{
    const uint32_t slot = uint32_t(feed.listTurn % kLists);
    if (!SignalPendingLocked(feed)) return false;
    const uint64_t done = feed.fence->GetCompletedValue();
    if (done == UINT64_MAX || done < feed.allocatorFence[slot]) return false;
    feed.screenProbe.Retire(done,feed.frame);
    if (FAILED(feed.allocators[slot]->Reset()) || FAILED(feed.list->Reset(feed.allocators[slot].Get(), nullptr))) return false;
    ++feed.listTurn;
    feed.listSlot = slot;
    feed.ngxRecorded = false;
    return true;
}

// The open recording onto the presenting queue, and the fence value that frees its allocator.
bool SubmitLocked(Feed& feed, bool dlssEvaluated) noexcept
{
    if (FAILED(feed.list->Close())) {
        Log(L"SceneFeed command list failed to close, withholding this frame");
        return false;
    }
    ID3D12CommandList* const lists[] = { feed.list.Get() };
    feed.queue->ExecuteCommandLists(1, lists);
    compose::Submitted(feed.queue.Get());
    // Reserve the value even on a failed Signal. No allocator (or DLSS resource) can then be reused
    // on the strength of the previous list's completion. Retry that signal before recording again.
    feed.allocatorFence[feed.listSlot] = ++feed.fenceValue;
    if (dlssEvaluated || feed.ngxRecorded) feed.dlssFence = feed.fenceValue;
    feed.signalPending = true;
    // Associate GPU references with this submission even if the first Signal
    // fails. A later signal on this queue also covers the submitted work.
    feed.screenProbe.Submitted(feed.listSlot,feed.allocatorFence[feed.listSlot]);
    if (SignalPendingLocked(feed)) return true;
    Log(L"SceneFeed could not fence the submitted list, holding the feed until the signal succeeds");
    return false;
}

// gamecam.1: the fill's counts that came back since `before` (feed.fillReport then), where every frame of them was composed
// with the game's camera, checked against the game's own vectors (live_policy::CameraTrust). `number`: this frame's.
void TrustGameCameraLocked(Feed& feed, const compose::FillReport& before, uint64_t number) noexcept
{
    const compose::FillReport& after = feed.fillReport;
    if (after.frames <= before.frames || after.game < before.game || after.judged < before.judged) return;
    const uint32_t frames = after.frames - before.frames, game = after.game - before.game, judged = after.judged - before.judged;
    if (game != frames) return;
    // gamecam.2: whatever CameraMotion is. The composer counts the texels off the game's camera, and of them those the
    // picture backs, on every frame composed with it (Elden Ring, 6 Dec, CameraMotion=game: a camera that was none went
    // unchecked while only CameraMotion=judged told).
    const uint64_t texels = after.texels - before.texels, empty = after.empty - before.empty;
    const uint64_t off = after.off - before.off, backed = after.backed - before.backed;
    const bool turning = feed.cameraTurnedFrame && number >= feed.cameraTurnedFrame
        && number - feed.cameraTurnedFrame <= live_policy::CameraTrust::kTurningFrames;
    // camtrust.1: and the picture of the world (where the game wrote no vector) under the camera's motion, JudgeCS's sums.
    live_policy::CameraPicture world;
    if (after.judgePoints >= before.judgePoints && after.still >= before.still && after.moved >= before.moved) {
        world.points = after.judgePoints - before.judgePoints;
        world.still = after.still - before.still;
        world.moved = after.moved - before.moved;
    }
    live_policy::CameraTrust& trust = feed.cameraTrust;
    if (!trust.Add(number, frames, judged == frames, texels, texels > empty ? texels - empty : 0, off, backed, turning, world))
        return;
    if (trust.lastAlone) {
        Log(L"scene camera: the game's camera does not explain how the picture moves (the world's picture moved/still %.2f on "
            L"the last telling frame; the game writes no vectors to ask): left out until frame %llu, the feed solving the "
            L"camera from the picture meanwhile (time %u)", trust.lastWorld,
            static_cast<unsigned long long>(trust.restUntil), trust.distrusts);
        return;
    }
    Log(L"scene camera: the game's camera disagreed with the game's own vectors (the last telling frame %.0f%% of them off "
        L"it, the picture backing it on %.0f%% of those; the world's picture moved/still %.2f, below 0 not told): left out "
        L"until frame %llu, the fill fitting the camera meanwhile (time %u; camera_motion=%hs)", 100.0 * trust.lastOff,
        100.0 * trust.lastBacked, trust.lastWorld, static_cast<unsigned long long>(trust.restUntil), trust.distrusts,
        live_policy::CameraMotionName(feed.cameraMotionUsed));
}

// A frame's audit results, capture, composition and DLSS, recorded on the open list. `color`: the back buffer about to
// be presented (null at the scene event); `image`: what the audit compares and DLSS reads when that is not `color`;
// `target`: where DLSS's image goes (the presentation back buffer, or the bridge's shared texture at the scene event).
// `number`: the frame's (feed.frame once its present has begun).
// d3d12taa.1: at a DirectX 12 game's anti-aliasing pass, `given` is the capture made of the game's own depth and
// vectors there, `list` the game's list everything is recorded on, and `target` the pass's output in `targetState`,
// written as `targetView` (RunDlssLocked).
// The generator needs the post-processed image in display coordinates. A game-provided layer always has priority.
ID3D12Resource* BeforeInterfaceLocked(Feed& feed, ID3D12Resource* color, const SceneCapture& capture,
    bool terminal, layers::Detector::Pair& pair) noexcept
{
    if (!capture.beforeUi || !color || feed.optiMenuOpen || !feed.list || !feed.device || !feed.fence
        || (feed.seat != Seat::eDlssg && !terminal)) return nullptr;
    ComPtr<ID3D12Device> owner;
    if (!single_overlay::native::OwnerDevice(capture.beforeUi, owner) || owner.Get() != feed.device.Get()) return nullptr;
    ++feed.layersSeen;
    pair = {color,capture.beforeUi,capture.beforeUiState,terminal,feed.switches.interfaceStands};
    auto* texture = feed.screenProbe.Record(feed.device.Get(),feed.list.Get(),feed.listSlot,
        feed.frame,feed.fence->GetCompletedValue(),pair);
    if (texture) ++feed.layersUsed;
    if (feed.layersSeen == 1 || (texture && !feed.layersReported) || feed.layersSeen % 600 == 0) {
        Log(L"screen layers: %hs, candidates=%llu selected=%llu, same-frame veto enabled, terminal=%d",
            feed.screenProbe.Reason(),static_cast<unsigned long long>(feed.layersSeen),
            static_cast<unsigned long long>(feed.layersUsed),int(terminal));
        if (texture) feed.layersReported = true;
    }
    return texture;
}

void PrepareLocked(Feed& feed, Prepared& out, uint64_t number, ID3D12Resource* color, const SceneColor* image,
    ID3D12Resource* target, const SceneCapture* given = nullptr, ID3D12GraphicsCommandList* list = nullptr,
    D3D12_RESOURCE_STATES targetState = D3D12_RESOURCE_STATE_PRESENT, DXGI_FORMAT targetView = DXGI_FORMAT_UNKNOWN) noexcept
{
    ID3D12GraphicsCommandList* const recording = list ? list : feed.list.Get();
    out.number = number;
    const auto& settings = Config();
    // Audit results of earlier frames.
    live_policy::AuditPair pairs[16];
    const uint32_t collected = compose::Collect(pairs, uint32_t(std::size(pairs)));
    const compose::FillReport fillBefore = feed.fillReport;
    compose::CollectFill(feed.fillReport);
    // What the camera did in the frames just collected, by the fit.
    const uint32_t fits = feed.fillReport.fitted - fillBefore.fitted;
    const bool cameraMoved = fits && (feed.fillReport.motion - fillBefore.motion) / double(fits) >= live_policy::kCameraMovedPixels;
    TrustGameCameraLocked(feed, fillBefore, number);
    for (uint32_t i = 0; i < collected; ++i) {
        const auto& result = pairs[i];
        const auto currentMotion = [&feed](const live_policy::AuditPair& pair) {
            return pair.compared && pair.velocityKey == feed.velocityKey && pair.velocityFormat == feed.velocityFormat
                && pair.velocityWidth == feed.velocityWidth && pair.velocityHeight == feed.velocityHeight;
        };
        if (result.alternative) {
            if (!i || pairs[i-1].alternative) continue;
            const auto& reference = pairs[i-1];
            if (reference.depthKey == feed.depthKey) {
                if (const auto key = feed.resources.Depth(reference,result)) {
                    if (Observes11(feed)) live11::DepthAudit(key); else live12::DepthAudit(key);
                    Log(L"depth edge comparison: selected #%llu",static_cast<unsigned long long>(key));
                }
            }
            if (currentMotion(reference)) {
                if (const auto key = feed.resources.Motion(feed.audit,reference,result,feed.motionLayout,number)) {
                    if (Observes11(feed)) live11::MotionAudit(key,true); else live12::MotionAudit(key,true);
                    Log(L"motion comparison: stronger reprojection from #%llu",static_cast<unsigned long long>(key));
                }
            }
            continue;
        }
        if (feed.depthContents.Add(result.depthKey, result.depthPoints, result.depthVaried))
            Log(L"depth target #%llu %hs (it differs from place to place at %u of %u points)",
                static_cast<unsigned long long>(result.depthKey), feed.depthContents.Empty(result.depthKey)
                ? "holds one value everywhere: nothing the game draws writes to it, so it is not the scene's depth"
                : "holds more than one value now", result.depthVaried, result.depthPoints);
        if (result.depthKey && result.depthKey == feed.depthKey) feed.orientation.Add(result.orient);
        if (feed.hypothesisCount && currentMotion(result)) feed.audit.Add(result, cameraMoved);
    }
    // A rejected texture gets another turn after a while.
    if (feed.hypothesisCount && feed.audit.Rest()) compose::ResetHistory(false);
    if (feed.hypothesisCount && feed.audit.State() == live_policy::AuditState::eLearning && !feed.audit.Hinted()) HintFromEngine(feed);
    if (Observes11(feed)) live11::SetMotionFamily(uint32_t(discovery::MotionFamily()));
    const bool flipKnown = feed.audit.FlipKnown();
    if (feed.hypothesisCount && (feed.audit.State() != feed.auditLogged || flipKnown != feed.auditFlipLogged
            || feed.audit.Turns() != feed.auditTurnsLogged)) {
        const live_policy::AuditState state = feed.audit.State();
        char decoding[32]{};
        live_policy::DescribeHypothesis(feed.hypotheses[feed.audit.Best()], decoding, std::size(decoding));
        Log(L"audit %hs after %u pairs: best=%hs ratio=%.3f nodata=%.2f skipped=%u losses=%u rejections=%u way_up=%hs turns=%u "
            L"watch=%.3f",
            state == live_policy::AuditState::eProven ? "PROVEN" : state == live_policy::AuditState::eRejected ? "REJECTED"
            : "learning again",
            feed.audit.Pairs(), decoding, feed.audit.BestRatio(), feed.audit.NoDataShare(), feed.audit.Skipped(), feed.audit.Losses(),
            feed.audit.Rejections(), flipKnown ? "known" : feed.audit.FlipOpen() ? "open" : "-", feed.audit.Turns(),
            feed.audit.WatchRatio());
        if (state != feed.auditLogged && state != live_policy::AuditState::eLearning) LogReadings(feed);
        if (state == live_policy::AuditState::eProven && flipKnown) {
            KeepLearnedReading(feed);
            // motionkeep.3: held for the game's next texture of this format (Audit::Hold), as it is against the
            // presented frame. A reading a game's call declared is the call's own.
            if (feed.audit.Best() < feed.hypothesisCount && !feed.hypotheses[feed.audit.Best()].declared) {
                feed.provenFormat = feed.velocityFormat;
                feed.provenReading = feed.imageUpsideDown ? TurnedReading(feed, feed.audit.Best()) : feed.audit.Best();
            }
        }
        if (feed.velocityKey && (feed.velocityKey >> 32) != (kGameKey >> 32) && state != live_policy::AuditState::eLearning) {
            const bool accepted = state == live_policy::AuditState::eProven;
            if (feed.vulkan) vulkan_observer::MotionJudged(feed.velocityKey, accepted);
            else if (Observes11(feed)) live11::MotionAudit(feed.velocityKey, accepted);
            else live12::MotionAudit(feed.velocityKey, accepted);
        }
        // A proof of this chain lost: the menu's mode keeps its size for a while (live_policy::ResolutionReady).
        if (state == live_policy::AuditState::eLearning && feed.auditLogged == live_policy::AuditState::eProven) feed.lostFrame = number;
        feed.auditLogged = state;
        feed.auditFlipLogged = flipKnown;
        feed.auditTurnsLogged = feed.audit.Turns();
    }

    // floor.2: the image compared now is the other way up from the one before (a Unity game between its scene event,
    // where it is the camera's texture, stored upside down, and the present). What was measured against the old one is
    // turned with it: the proven reading to its counterpart, the edges' votes, the depth's way up. The luma kept and
    // the sums on their way back are of the old image, and DLSS starts again on the turned picture.
    const bool upsideDown = image && image->upsideDown;
    if (feed.imageKnown && upsideDown != feed.imageUpsideDown) {
        uint32_t map[live_policy::kMaxHypotheses]{};
        char before[32] = "-", after[32] = "-";
        if (feed.hypothesisCount) {
            live_policy::DescribeHypothesis(feed.hypotheses[feed.audit.Best()], before, std::size(before));
            if (live_policy::MirrorMap(feed.hypotheses, feed.hypothesisCount, map)) feed.audit.Mirror(map);
            else feed.audit.Start(feed.hypothesisCount, feed.hypotheses);
            live_policy::DescribeHypothesis(feed.hypotheses[feed.audit.Best()], after, std::size(after));
        }
        feed.orientation.Mirror();
        feed.flip.flipped = !feed.flip.flipped;
        compose::ResetHistory();
        feed.dlss.Stop();
        Log(L"the picture is compared with %hs now: the reading turned %hs -> %hs (%hs), the depth's way up and the edges' votes "
            L"with it", upsideDown ? "the camera's texture (stored upside down)" : "the presented frame", before, after,
            live_policy::AuditStateName(feed.audit.State()));
    }
    feed.imageUpsideDown = upsideDown;
    feed.imageKnown = true;

    SceneCapture& capture = out.capture;
    capture = SceneCapture{};
    if (given) capture = *given;
    else if (feed.bridged) bridge::Capture(capture);
    else if (feed.optiD3D11) live_opti::Capture11(capture);
    else live12::Capture(feed.list.Get(), capture);

    // Only the terminal, full-display path can exchange its colour input
    // and output. Keep actual sub-rectangles, lower-resolution game images,
    // game inputs and in-pass replacements on their original routes.
    layers::Detector::Pair layerPair;
    ID3D12Resource* separated = nullptr;
    SceneColor clean;
    if (!list && !given && !image && target && color == target && targetState == D3D12_RESOURCE_STATE_PRESENT) {
        const bool terminal = feed.switches.dlss && DlssCarried(feed) && feed.dlssRefused < kDlssRefusals;
        separated = BeforeInterfaceLocked(feed,color,capture,terminal,layerPair);
        if (separated) {
            const auto source = separated->GetDesc();
            clean = {separated,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,uint32_t(source.Width),source.Height,source.Format};
            image = &clean;
            target = separated;
            targetState = clean.state;
        }
    }
    // Capture allocations can outlive their contents. Exclude stale inputs before source
    // selection, calibration, or submission to any generator, including the OptiScaler route.
    const bool retainedDepth = capture.depth && !capture.depthFresh;
    const bool retainedMotion = capture.velocity && !capture.velocityFresh;
    if (retainedDepth || retainedMotion) {
        if (retainedDepth) ++feed.retainedDepth;
        if (retainedMotion) ++feed.retainedMotion;
        if (feed.retainedDepth + feed.retainedMotion <= 4)
            Log(L"current frame only: retained depth=%d motion=%d ignored, frame=%llu", int(retainedDepth),
                int(retainedMotion), static_cast<unsigned long long>(number));
    }
    // V1.8.1: a depth that keeps going away is left out until it stays (live_policy::DepthSteady).
    if (!given && !capture.gameInput) {
        const bool before = feed.depthSteady.held;
        if (!feed.depthSteady.Update(capture.depth && capture.depthFresh)) capture.depthFresh = false;
        if (before != feed.depthSteady.held && ++feed.depthHolds <= 12)
            Log(L"scene depth %hs", feed.depthSteady.held
                ? "keeps going away: left out until it has been there without a break, so DLSS stays off instead of switching" : "is steady again: used");
    }
    if (!capture.depthFresh) {
        capture.depth = nullptr;
        capture.depthWidth = capture.depthHeight = 0;
        capture.reversedKnown = capture.reversed = false;
        if (!capture.gameInput) capture.gameCameraKnown = false;
    }
    if (!capture.velocityFresh) {
        capture.velocity = nullptr;
        capture.velocityWidth = capture.velocityHeight = 0;
    }
    const bool newDepthTarget = capture.depth && capture.depthKey != feed.depthKey;
    if (newDepthTarget) {
        feed.orientation.Reset();
        feed.depthContents.Start(capture.depthKey);
        feed.depthKey = capture.depthKey;
        Log(L"depth target #%llu read=%u %ux%u draws=%u reversed=%d/%d", static_cast<unsigned long long>(capture.depthKey),
            unsigned(capture.depthRead), capture.depthWidth, capture.depthHeight, capture.depthDraws, capture.reversedKnown,
            capture.reversed);
    }
    // Diagnostics (floor.1, [SceneFeed] IgnoreVelocity / IgnoreDepth): what was captured is taken as not found, so any
    // game shows what one without a velocity texture, or without a depth the observer can find, gets.
    if (feed.switches.ignoreVelocity) {
        capture.velocity = nullptr;
        capture.velocityFresh = false;
        capture.velocityWidth = capture.velocityHeight = 0;
    }
    if (feed.switches.ignoreDepth) {
        capture.depth = nullptr;
        capture.depthFresh = false;
        capture.depthWidth = capture.depthHeight = 0;
        capture.reversedKnown = capture.reversed = false;
        capture.gameCameraKnown = false;   // the game's ClipToPrevClip reads the depth it was drawn with
    }
    const uint64_t observedLayout = capture.velocity && !capture.gameInput ? ReadingLayout(feed,capture) : 0;
    // A missing pass or a missed depth sample must not churn a proven path.
    // A new positively identified layout, including a new route, must requalify.
    const bool changedLayout = observedLayout && observedLayout != feed.motionLayout
        && ((observedLayout >> 60) != (feed.motionLayout >> 60)
            || (capture.depth && ((observedLayout & (1ull << 59)) || !(feed.motionLayout & (1ull << 59)))));
    const bool sameTexture = capture.velocity && capture.velocityKey == feed.velocityKey && capture.velocityFormat == feed.velocityFormat
        && capture.velocityWidth == feed.velocityWidth && capture.velocityHeight == feed.velocityHeight;
    if (capture.velocity && changedLayout && feed.hypothesisCount
        && live_policy::LayoutMemory::Follows(sameTexture, feed.motionLayout, observedLayout)) {
        // motionkeep.1: the same texture in another render layout keeps its audit.
        feed.motionLayout = observedLayout;
        if (feed.layouts.Follow(observedLayout, number))
            Log(L"velocity candidate #%llu: another render layout (%016llx) around the same texture; the audit goes on and "
                L"compares every frame for %llu frames", static_cast<unsigned long long>(capture.velocityKey),
                static_cast<unsigned long long>(observedLayout),
                static_cast<unsigned long long>(live_policy::LayoutMemory::kRecheckFrames));
    } else if (capture.velocity && (!sameTexture || changedLayout))
        RestartAudit(feed, capture,number);
    // V1.8: a game's declared readings follow the scale it declares this frame (dynamic resolution changes it).
    if (capture.gameInput && feed.hypothesisCount)
        live_policy::SetDeclaredScale(feed.hypotheses, feed.hypothesisCount, capture.gameScaleX, capture.gameScaleY);

    live_policy::FeedInputs inputs;
    inputs.attached = true;
    // flat2d.1: a depth target nothing was written to is none. It is still measured below, until it holds a scene. What
    // the game itself handed over (`given`, its upscaler's inputs) is its word on its depth.
    const bool foundDepth = capture.depth && !capture.gameInput && !given && settings.depth == live_policy::DepthMode::eScene;
    // flat2d.6: or the game's main camera says the picture is flat, where the depth target has not told.
    const bool observed = !capture.gameInput && !given && settings.depth == live_policy::DepthMode::eScene;
    const unity_screen::Projection projection = unity_screen::MainCameraProjection();
    const bool flatCamera = projection == unity_screen::Projection::eOrthographic;
    const bool flat = observed && feed.switches.depthContents && feed.flatPicture.Update(foundDepth, capture.reversedKnown,
        feed.depthContents.Empty(capture.depthKey), feed.depthContents.Full(capture.depthKey), flatCamera,
        projection == unity_screen::Projection::ePerspective);
    if (!given && flat != feed.flat) {
        feed.flat = flat;
        if (feed.flatLogs < 16) {
            ++feed.flatLogs;
            Log(L"the picture is %hs (depth %hs, main camera %hs)", flat ? "a 2D game's: no DLSS, the generator finds its own motion"
                : "not a 2D game's", foundDepth ? feed.depthContents.Name() : "not captured",
                flatCamera ? "orthographic"
                : projection == unity_screen::Projection::ePerspective ? "perspective" : "not read");
        }
    }
    const bool depthEmpty = foundDepth && flat;
    const bool usedDepth = capture.depth && !depthEmpty;
    // flat2d.3: nor is a camera read at the draws into it the scene's. In Vampire Survivors it stood still on every frame
    // of a game that scrolls, and stood in for what the picture itself said of its motion.
    // flat2d.4: and without the picture's layers no motion is made up for a 2D game: the generator finds its own.
    if (flat) capture.gameCameraKnown = capture.gameCameraStored = false;
    inputs.depth = usedDepth || settings.depth == live_policy::DepthMode::eBlank;
    inputs.candidate = capture.velocity != nullptr && feed.hypothesisCount != 0;
    inputs.audit = feed.audit.State();
    inputs.mode = settings.motion;
    // floor.1: a frame without the scene's depth is fed all the same, and one without proven vectors gets the
    // camera's motion from the picture.
    inputs.pictureOnly = feed.switches.pictureOnly;
    inputs.pictureCamera = feed.switches.pictureCamera && (!flat || feed.switches.pictureLayers);
    const live_policy::FeedDecision decision = live_policy::Decide(inputs);
    out.decision = decision;
    // OptiScaler may run XeFG behind its DLSS-G output too. Only stabilize observed
    // inputs here. Game-declared depth and explicit diagnostic choices keep their own rules.
    live_policy::GeneratorDepth::Step depthStep;
    auto nextDepth = feed.optiDepth;
    if (feed.opti && !capture.gameInput && !feed.switches.ignoreDepth && settings.depth == live_policy::DepthMode::eScene) {
        const auto desc = color && !image ? color->GetDesc() : D3D12_RESOURCE_DESC{};
        // Same choice of grid as compose::Record: actual depth, velocity, then picture.
        const live_policy::GeneratorDepth::Layout layout{
            usedDepth ? capture.depthWidth : capture.velocity ? capture.velocityWidth : image ? image->width : uint32_t(desc.Width),
            usedDepth ? capture.depthHeight : capture.velocity ? capture.velocityHeight : image ? image->height : desc.Height,
            image ? image->left : 0, image ? image->top : 0, image ? image->format : desc.Format, upsideDown};
        depthStep = nextDepth.Update(number, layout, capture.gameReset, usedDepth,
            {capture.reversedKnown, capture.reversed});
        out.holdOptiDepth = depthStep.hold;
    } else nextDepth = {};
    const uint32_t sources = (usedDepth ? 1u : 0u) | (uint32_t(decision.motion) << 1)
        | (capture.gameInput << 8) | (upsideDown ? 0x80u : 0u) | 0x40u | (separated ? 0x10000u : 0u);
    // Only where the motion comes from changed, between the game's vectors and the picture camera: the history goes on.
    const bool handover = feed.lastInputs && ((feed.lastInputs ^ sources) & ~(3u << 1)) == 0 && feed.switches.pictureCamera
        && feed.switches.cameraFill
        && live_policy::MotionHandover(live_policy::MotionSource((feed.lastInputs >> 1) & 3u), decision.motion);
    // depthmiss.1: nor does one frame without the depth end the camera (live_policy::CameraThroughMiss). The generator
    // keeps its pair over it as below, and what the audit and the orientation measured starts over as it did.
    const bool throughMiss = live_policy::CameraThroughMiss(depthStep, feed.lastInputs, sources, capture.gameReset, newDepthTarget);
    // A second one in a row does: its fits go, as they did on the first.
    if (feed.throughMiss && !usedDepth) compose::ForgetCamera();
    feed.throughMiss = throughMiss && !usedDepth;
    if (throughMiss) compose::ResetHistory(false);
    else if ((feed.lastInputs && feed.lastInputs != sources && !handover) || capture.gameReset || depthStep.reset || depthStep.hold) {
        compose::ResetHistory();
        // The camera fit and audits still lose their depth history. FG can keep its pair
        // only if the missing depth is the sole change, with the same motion source.
        if (!depthStep.bridge || (feed.lastInputs ^ sources) != 1u || depthStep.reset) feed.resetGenerator = true;
    }
    feed.lastInputs = sources;

    // Which way up the scene's targets are stored: the setting, else a velocity reading the picture has told from
    // its mirror image, else the image's edges against the depth's, else what the picture said before.
    feed.flip = live_policy::DecideFlip(feed.switches.flip, feed.hypothesisCount != 0 && feed.audit.FlipKnown(),
        feed.hypothesisCount != 0 && feed.hypotheses[feed.audit.Best()].flipped, feed.orientation.Verdict(), feed.flip);
    if (feed.flip.flipped != feed.flipLogged.flipped || feed.flip.source != feed.flipLogged.source) {
        Log(L"scene depth is read %hs, on the word of: %hs (setting=%hs; edge votes as_stored=%u mirrored=%u neither=%u)",
            feed.flip.flipped ? "with its rows mirrored" : "as stored", live_policy::FlipSourceName(feed.flip.source),
            live_policy::FlipName(feed.switches.flip), feed.orientation.Votes(false), feed.orientation.Votes(true),
            feed.orientation.Neither());
        if (feed.flip.flipped != feed.flipLogged.flipped) feed.dlss.Stop();   // DLSS starts again on the turned depth
        feed.flipLogged = feed.flip;
    }
    // unityview.1: Unity's camera runs as its depth is stored; the composer counts rows as the image it composes with
    // does, which is the other way where the depth is read mirrored (the presented frame against Unity's render
    // texture). Dropped while the switch is off.
    if (capture.gameCameraKnown && capture.gameCameraStored) {
        if (!feed.switches.cameraRead) capture.gameCameraKnown = false;
        else if (feed.flip.flipped) live_policy::TurnCameraRows(capture.gameCamera);
        capture.gameCameraStored = false;
    }
    // gamecam.1: a camera of the game's that disagreed with the game's own vectors rests (TrustGameCameraLocked); the fill
    // fits the camera meanwhile. One in use tells the trust whether it turns.
    if (capture.gameCameraKnown) {
        if (!feed.cameraTrust.Trusted(number)) {
            capture.gameCameraKnown = false;
            ++feed.cameraLeftOut;
        } else {
            ++feed.cameraUsedFrames;
            const uint32_t turnWidth = capture.depthWidth ? capture.depthWidth : capture.velocityWidth;
            const uint32_t turnHeight = capture.depthWidth ? capture.depthHeight : capture.velocityHeight;
            if (live_policy::CameraTurnPixels(capture.gameCamera, turnWidth, turnHeight) >= live_policy::CameraTrust::kTurningPixels)
                feed.cameraTurnedFrame = number;
        }
    }

    compose::Inputs composing;
    composing.scene = &capture;
    composing.depth = settings.depth;
    composing.blankEncoding = depthStep.blank;
    if (feed.seat == Seat::eXemfg && mfgunlock::scenefeed::callbacks().xemfg_reversed)
        composing.generatorReversed = mfgunlock::scenefeed::callbacks().xemfg_reversed();
    composing.depthFlipped = feed.flip.flipped;
    // The camera's render texture at the scene event: the generator gets the outputs the presented image's way up too.
    composing.screenFlipped = image && image->upsideDown;
    composing.motion = decision.motion;
    // Where the game left no vector, the camera's own motion (the composer judges each frame whether to use it).
    composing.fill = feed.switches.cameraFill;
    // motionkeep.1: the picture speaks for the places the game left empty, and near ones are the world in a game whose
    // camera is known.
    composing.fillPicture = feed.switches.pictureCamera;
    composing.worldNear = live_policy::WorldNear(feed.cameraUsedFrames, feed.cameraTrust.distrusts);
    composing.light = feed.switches.carriedLight;
    composing.layers = feed.switches.pictureLayers;
    composing.depthEmpty = depthEmpty;
    composing.depthMissed = feed.throughMiss;
    // The game's own camera where the observer read it this frame (ue4view.1), in place of the fit.
    // V1.8: and the camera a frame generator of the game's was handed (its capture carries it only with GameInputCamera on).
    // unityview.1: and Unity's camera at the scene's depth draws.
    composing.gameCamera = feed.switches.unrealView || feed.switches.cameraRead || capture.gameInput != 0;
    // CameraMotion=auto: judged where the frame's camera is the game's own, the game's vectors where it is a fit.
    composing.cameraMotion = live_policy::CameraMotionFor(feed.switches.cameraMotion, composing.gameCamera && capture.gameCameraKnown);
    feed.cameraMotionUsed = composing.cameraMotion;
    if (decision.motion == live_policy::MotionSource::eVelocity)
        composing.decode = live_policy::DecodeOf(feed.hypotheses[feed.audit.Best()], capture.velocityWidth, capture.velocityHeight);
    // While learning every frame is audited, and so it is while a proven reading has still to be told from its
    // mirror image. After that, two frames in a row every so often keep watch (the first only stores the image the
    // second is compared with).
    const uint64_t phase = number % live_policy::kWatchEveryFrames;
    if (inputs.candidate && capture.velocityFresh && settings.motion != live_policy::MotionMode::eZero
        && feed.audit.State() != live_policy::AuditState::eRejected) {
        const bool learning = feed.audit.State() == live_policy::AuditState::eLearning || feed.audit.FlipOpen()
            || feed.layouts.Recheck(number);
        if (!learning && phase == 0) compose::ResetHistory(false);
        composing.audit = learning || phase < 2;
        composing.hypotheses = feed.hypotheses;
        composing.hypothesisCount = feed.hypothesisCount;
    }
    // The depth's orientation is measured on every frame until the picture has settled it, then on the watch's
    // second frame (the luma is made for that one anyway).
    composing.orient = capture.depth != nullptr && capture.depthFresh && settings.depth == live_policy::DepthMode::eScene
        && feed.switches.flip == live_policy::Flip::eAuto
        && (capture.otherDepth.texture || feed.orientation.Verdict() == live_policy::Orient::eUnknown || phase == 1);
    // And its contents until it held a scene once (flat2d.1), or behind a flat camera one that fills the picture (flat2d.7).
    if (foundDepth && capture.depthFresh && feed.switches.depthContents
        && !(flatCamera ? feed.depthContents.Full(capture.depthKey) : feed.depthContents.Settled(capture.depthKey)))
        composing.orient = true;
    // The image the audit compares and DLSS reads: the camera's at the scene event (the scene alone), or a bridged
    // game's own when it is smaller than its window (the back buffer holds it stretched), else the back buffer.
    if (image) {
        composing.color = image->texture;
        composing.colorState = image->state;
        composing.colorLeft = image->left;
        composing.colorTop = image->top;
        composing.colorWidth = image->width;
        composing.colorHeight = image->height;
    } else if (!image && color) {
        composing.color = color;
        composing.colorState = D3D12_RESOURCE_STATE_PRESENT;
    } else composing.audit = composing.orient = false;
    // OptiScaler draws its menu into the image before the feed reads it: no picture to judge readings by.
    if (feed.optiMenuOpen) composing.audit = composing.orient = false;

    // gameinputs.6: the picture's own jitter step from the frame recorded last to this one (compose::Inputs::jitterStep).
    float jitterX = 0.0f, jitterY = 0.0f;
    FrameJitterLocked(feed, capture, jitterX, jitterY);
    composing.jitterStepX = feed.composedJitterX - jitterX;
    composing.jitterStepY = feed.composedJitterY - jitterY;
    // optiinput.5: OptiScaler's queue gives the fits back later than the feed's own seats
    // (live_policy::kOptiCameraFitFrames).
    if (feed.opti) composing.cameraFitFrames = live_policy::kOptiCameraFitFrames;

    out.frame = FeedFrame{};
    out.composed = compose::Record(recording, composing, out.frame);
    if (out.composed) {
        feed.optiDepth = nextDepth;
        if ((depthStep.blank.known || depthStep.hold) && feed.optiDepthNotes < 8) {
            ++feed.optiDepthNotes;
            Log(L"OptiScaler FG depth frame=%llu %hs reversed=%d scene=%d", static_cast<unsigned long long>(number),
                depthStep.hold ? "held_ambiguous" : "flat_far", out.frame.reversed, out.frame.sceneDepth);
        }
        feed.composedJitterX = jitterX;
        feed.composedJitterY = jitterY;
    }
    // The fill's fitted camera goes to the generator as its ClipToPrevClip unless GeneratorCamera=0 (the A/B against
    // a camera that stands still).
    if (!feed.switches.generatorCamera && out.frame.cameraKnown) {
        out.frame.cameraKnown = false;
        out.frame.cameraWhy = "switched_off";
    }
    // flat2d.4: nothing turns in a 2D game. A scroll fitted as a camera's turn added up to one facing backwards
    // (Vampire Survivors, 22 Dec).
    if (flat) {
        out.frame.cameraKnown = false;
        out.frame.cameraWhy = "2d";
    }
    // The rest of the generator's camera (camfov.1): its field of view and whether its pose follows the fits.
    out.frame.generatorFov = feed.switches.generatorFov;
    out.frame.generatorPose = feed.switches.generatorPose && !flat;
    // floor.1: a Unity game's main camera tells its own field of view (unity_screen.h); it stands in for the estimate
    // while the switch asks for one. An orthographic camera has none.
    if (feed.switches.generatorFov < 0.0f && feed.switches.unityVectors) {
        const unity_screen::Outcome unity = unity_screen::Last();
        if (unity.lensKnown && !unity.orthographic && unity.fovDegrees >= 5.0f && unity.fovDegrees <= 170.0f) {
            out.frame.generatorFov = unity.fovDegrees * 3.14159265358979323846f / 180.0f;
            out.frame.generatorFovGame = true;
        }
    }
    out.dlss = RunDlssLocked(feed, capture, out.composed, out.frame, target, image, recording, targetState, targetView);
    if (feed.opti && (feed.resetGenerator || depthStep.reset)) out.frame.reset = true;
    if (separated) {
        if (out.dlss.evaluated) feed.screenProbe.Restore(recording,layerPair,separated);
        out.frame.hudless = separated;
        out.frame.hudlessState = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
}

// At the present of a frame whose scene event ran DLSS: whether its image is what the frame shows. In place it was copied
// over the back buffer; from a render texture the game had to read it in the camera's place, and with a smaller
// screen texture also draw its interface through the window (live11::LastRedirect, closed at this present).
bool SceneShownLocked(Feed& feed) noexcept
{
    // optiupscale.1: OptiScaler's DirectX 11 route says it in the bridge's words.
    const char* const why = feed.optiD3D11 ? live_opti::SceneWhy() : bridge::SceneWhy();
    bool shown = false;
    const live11::RedirectOutcome redirect = live11::LastRedirect();
    if (why && (!strcmp(why, "in_place") || !strcmp(why, "taa") || !strcmp(why, "unity_scale_draw"))) shown = true;
    else if (why && !strcmp(why, "upscaled"))
        shown = redirect.opened && !redirect.failed && redirect.substitutions && (redirect.stretched || !redirect.binds);
    if (shown) {
        feed.sceneGiveUp.Shown(true, ModeLocked(feed), unity_screen::SceneCameras());
        ++feed.sceneShown;
        return true;
    }
    if (!feed.sceneMissLogged) {
        feed.sceneMissLogged = true;
        Log(L"scene event: DLSS ran but its image did not reach the screen (scene=%hs window opened=%d closed_early=%d (%hs) "
            L"reads_swapped=%u camera_binds=%u screen_binds=%u stretched=%d); that frame's jitter is taken back", why ? why : "-",
            redirect.opened, redirect.failed, redirect.why && *redirect.why ? redirect.why : "-", redirect.substitutions,
            redirect.cameraBinds, redirect.binds, redirect.stretched);
    }
    const bool retrying = feed.sceneGiveUp.Retrying();
    const live_policy::DlssMode mode = ModeLocked(feed);
    if (feed.sceneGiveUp.Shown(false, mode, unity_screen::SceneCameras())) {
        // DLSS goes on with the finished frame, the other picture.
        feed.dlss.Stop();
        Log(L"scene event: DLSS's image missed the screen %u frames in a row%hs: DLSS runs on the finished frame for dlss mode %ls "
            L"until it is tried again (another mode, another camera, or in %u frames)",
            retrying ? live_policy::kSceneRetryUnshown : live_policy::kSceneUnshownLimit, retrying ? " again" : "",
            live_policy::DlssModeKey(mode), feed.sceneGiveUp.Wait());
    }
    return false;
}

// ---------------------------------------------------------------- V1.8 game inputs at the present
// The capture of a taken-over frame generation's inputs (the tap's copies of what the game handed over).
SceneCapture CaptureOfFg(const Feed& feed, const game_inputs::FgFrame& fg) noexcept
{
    SceneCapture capture{};
    capture.depth = fg.depth;
    capture.depthRead = DXGI_FORMAT(game_inputs::DepthRead(uint32_t(fg.depthFormat)));
    capture.depthWidth = fg.depthWidth;
    capture.depthHeight = fg.depthHeight;
    capture.depthFresh = true;
    capture.reversedKnown = fg.call.flagsKnown;
    capture.reversed = fg.call.inverted;
    capture.depthKey = kGameKey | uint64_t(fg.runtime);
    capture.velocity = fg.motion;
    capture.velocityFormat = DXGI_FORMAT(game_inputs::TypedColor(uint32_t(fg.motionFormat)));
    capture.velocityWidth = fg.motionWidth;
    capture.velocityHeight = fg.motionHeight;
    capture.velocityFresh = true;
    capture.velocityKey = kGameKey | (uint64_t(fg.runtime) << 8);
    capture.gameInput = uint32_t(fg.runtime);
    capture.gameScaleX = fg.call.motionScaleX;
    capture.gameScaleY = fg.call.motionScaleY;
    capture.jitterDeclared = true;
    capture.gameJitterX = fg.call.jitterX;
    capture.gameJitterY = fg.call.jitterY;
    capture.gameReset = fg.call.reset;
    if (fg.call.cameraKnown && feed.switches.gameCamera) {
        capture.gameCameraKnown = true;
        std::memcpy(capture.gameCamera, fg.call.camera, sizeof(capture.gameCamera));
    }
    return capture;
}

// Says once per reason why the interface of a taken-over frame generation could not be put over the frame.
void InterfaceNote(Feed& feed, const char* why) noexcept
{
    if (!strcmp(why, feed.uiLogged)) return;
    feed.uiLogged = why;
    Log(L"the game's interface for its taken-over frame generation: %hs", why);
}

// The texture the frame is copied into before the interface goes over it, at the back buffer's size and format.
bool EnsureHudlessCopyLocked(Feed& feed, const D3D12_RESOURCE_DESC& backBuffer) noexcept
{
    if (feed.hudlessCopy) {
        const D3D12_RESOURCE_DESC desc = feed.hudlessCopy->GetDesc();
        if (desc.Width == backBuffer.Width && desc.Height == backBuffer.Height && desc.Format == backBuffer.Format) return true;
        if (!DrainLocked(feed)) return false;   // a list still in flight may read it
        feed.hudlessCopy.Reset();
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = backBuffer.Width;
    desc.Height = backBuffer.Height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = backBuffer.Format;
    desc.SampleDesc.Count = 1;
    return SUCCEEDED(feed.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        nullptr, IID_PPV_ARGS(feed.hudlessCopy.ReleaseAndGetAddressOf()))) && feed.hudlessCopy;
}

// The pipeline that draws an interface texture over the back buffer with its alpha (straight or premultiplied): the
// DLSS image's root signature and shaders (EnsureShowLocked), blended.
bool EnsureUiLocked(Feed& feed, DXGI_FORMAT target, bool premultiplied) noexcept
{
    if (feed.uiFailed) return false;
    if (feed.uiPipeline && feed.uiFormat == target && feed.uiPremultiplied == premultiplied) return true;
    if (!EnsureShowLocked(feed, target)) { feed.uiFailed = true; return false; }
    if (!feed.uiViews || !feed.uiTargets) {
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.NumDescriptors = kLists;   // one per recording in rotation: a list still in flight keeps its own
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(feed.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(feed.uiViews.ReleaseAndGetAddressOf())))) { feed.uiFailed = true; return false; }
        heap.NumDescriptors = 1;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(feed.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(feed.uiTargets.ReleaseAndGetAddressOf())))) { feed.uiFailed = true; return false; }
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = feed.showRoot.Get();
    desc.VS = dxbc::ShowVS;
    desc.PS = dxbc::ShowPS;
    D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = premultiplied ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
    blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    desc.SampleMask = ~0u;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = target;
    desc.SampleDesc.Count = 1;
    if (feed.uiPipeline && !DrainLocked(feed)) return false;
    if (FAILED(feed.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(feed.uiPipeline.ReleaseAndGetAddressOf()))) || !feed.uiPipeline) {
        feed.uiFailed = true;
        return false;
    }
    feed.uiFormat = target;
    feed.uiPremultiplied = premultiplied;
    return true;
}

// An interface texture of the back buffer's size drawn over the back buffer (in PRESENT, left in it) with its alpha.
void DrawUiLocked(Feed& feed, const game_inputs::Interface& ui, ID3D12Resource* backBuffer, const D3D12_RESOURCE_DESC& desc) noexcept
{
    const D3D12_RESOURCE_DESC uiDesc = ui.texture->GetDesc();
    if (uiDesc.Width != desc.Width || uiDesc.Height != desc.Height) return InterfaceNote(feed, "its texture is not the frame's size");
    if (!EnsureUiLocked(feed, desc.Format, ui.premultiplied)) return InterfaceNote(feed, "no pipeline to draw it with");
    ID3D12GraphicsCommandList* const list = feed.list.Get();
    const UINT increment = feed.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE view = feed.uiViews->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE table = feed.uiViews->GetGPUDescriptorHandleForHeapStart();
    view.ptr += SIZE_T(feed.listSlot) * increment;
    table.ptr += UINT64(feed.listSlot) * increment;
    D3D12_SHADER_RESOURCE_VIEW_DESC read{};
    read.Format = DXGI_FORMAT(game_inputs::TypedColor(uint32_t(uiDesc.Format)));
    read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    read.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    read.Texture2D.MipLevels = 1;
    feed.device->CreateShaderResourceView(ui.texture, &read, view);
    const D3D12_CPU_DESCRIPTOR_HANDLE target = feed.uiTargets->GetCPUDescriptorHandleForHeapStart();
    feed.device->CreateRenderTargetView(backBuffer, nullptr, target);
    const auto found = D3D12_RESOURCE_STATES(ui.textureState);
    const bool moveUi = (ui.textureState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0;
    D3D12_RESOURCE_BARRIER barriers[2];
    UINT count = 0;
    barriers[count++] = Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (moveUi) barriers[count++] = Transition(ui.texture, found, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(count, barriers);
    ID3D12DescriptorHeap* const heaps[] = {feed.uiViews.Get()};
    const D3D12_VIEWPORT viewport = {0.0f, 0.0f, float(desc.Width), float(desc.Height), 0.0f, 1.0f};
    const D3D12_RECT scissor = {0, 0, LONG(desc.Width), LONG(desc.Height)};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(feed.showRoot.Get());
    list->SetPipelineState(feed.uiPipeline.Get());
    list->SetGraphicsRootDescriptorTable(0, table);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &target, FALSE, nullptr);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    count = 0;
    barriers[count++] = Transition(backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (moveUi) barriers[count++] = Transition(ui.texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, found);
    list->ResourceBarrier(count, barriers);
}

// A FidelityFX resource for the game's present callback.
game_inputs::abi::ffx::Resource FfxResourceOf(ID3D12Resource* resource, uint32_t state) noexcept
{
    game_inputs::abi::ffx::Resource out{};
    if (!resource) return out;
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    out.resource = resource;
    out.description.type = 2;   // FFX_API_RESOURCE_TYPE_TEXTURE2D
    out.description.format = game_inputs::FfxSurfaceFormat(uint32_t(desc.Format));
    out.description.width = uint32_t(desc.Width);
    out.description.height = desc.Height;
    out.description.depth = 1;
    out.description.mipCount = desc.MipLevels;
    out.state = state;
    return out;
}

// The interface a taken-over frame generation puts over each frame, over this one (on the feed's list, the back buffer in
// PRESENT): the game's present callback, called as AMD's swap chain calls it for a frame it rendered, or its interface
// texture drawn over the frame. The frame as the game presented it is kept first: it is the HUD-less image DLSS-G gets
// when the game hands none of its own.
void ComposeInterfaceLocked(Feed& feed, const game_inputs::FgFrame& fg, ID3D12Resource* backBuffer, ID3D12Resource*& hudless,
    uint32_t& hudlessState) noexcept
{
    if (fg.hudless) {
        hudless = fg.hudless;
        hudlessState = fg.hudlessState;
    }
    const bool callback = fg.ui.callback != nullptr;
    if (!callback && !fg.ui.texture) return;
    const D3D12_RESOURCE_DESC desc = backBuffer->GetDesc();
    if (!EnsureHudlessCopyLocked(feed, desc)) return InterfaceNote(feed, "no texture to keep the frame in");
    ID3D12GraphicsCommandList* const list = feed.list.Get();
    ID3D12Resource* const copy = feed.hudlessCopy.Get();
    D3D12_RESOURCE_BARRIER barriers[2] = {
        Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(copy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    list->ResourceBarrier(2, barriers);
    list->CopyResource(copy, backBuffer);
    barriers[0] = Transition(backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    barriers[1] = Transition(copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(2, barriers);
    if (!hudless) {
        hudless = copy;
        hudlessState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (!callback) return DrawUiLocked(feed, fg.ui, backBuffer, desc);
    game_inputs::abi::ffx::CallbackFrameGenerationPresent params{};
    params.header.type = game_inputs::abi::ffx::kCallbackFrameGenerationPresent;
    params.device = fg.ui.device ? static_cast<void*>(fg.ui.device) : static_cast<void*>(feed.device.Get());
    params.commandList = list;
    params.currentBackBuffer = FfxResourceOf(copy, game_inputs::kFfxStateComputeRead);
    if (fg.ui.texture) params.currentUi = FfxResourceOf(fg.ui.texture, game_inputs::FfxStateOf(fg.ui.textureState));
    params.outputSwapChainBuffer = FfxResourceOf(backBuffer, game_inputs::kFfxStatePresent);
    params.isGeneratedFrame = false;
    params.frameId = fg.call.frameId;
    uint32_t result = 1;
    try {
        result = fg.ui.callback(&params, fg.ui.callbackContext);
    } catch (...) {}
    if (result != 0) InterfaceNote(feed, "the game's present callback failed");
}

// The layer view's reason codes and the log's words for what it shows.
const char* LayerDepthName(const FeedFrame& frame, bool composed) noexcept
{
    if (!composed || !frame.depth) return "none";
    if (!frame.sceneDepth) return "flat_far_plane";
    return !frame.reversedKnown ? "scene_direction_unknown" : frame.reversed ? "scene_reversed" : "scene";
}
const char* LayerMotionName(const FeedFrame& frame, bool composed) noexcept
{
    if (!composed || !frame.motion) return "none";
    return frame.sceneMotion ? "game" : frame.pictureMotion ? "picture_camera" : "zero";
}

// layerview.1: the layer view over the frame about to be presented (layer_view.h), on the feed's list after the
// composer, DLSS and a taken-over frame generation's interface, and before the seat's BeforePresent: it shows the depth
// and vectors in `frame`, the presented image's way up, as the generator gets them. While it is drawn the DLSS-G seat
// gets the frame from before it as its HUD-less image (a HUD-less image the game handed over stays) and no interface
// texture, so whatever differs from that image (the view, the game's interface, and the menu drawn over it after this)
// is kept as it is in generated frames instead of being moved with the scene ([SceneFeed] LayerViewHudless=0: it is
// generated with the frame). XeMFG generates it with the frame.
void LayerViewLocked(Feed& feed, ID3D12Resource* backBuffer, FeedFrame& frame, bool composed) noexcept
{
    const live_policy::LayerView view = feed.switches.layerView;
    feed.layerViewDrawn = feed.layerViewSteady = false;
    feed.layerViewWhy = "";
    if (view == live_policy::LayerView::eOff) {
        // Turned off: its two frame copies (each the back buffer's size) go, once nothing in flight reads them.
        if (layer_view::Holding() && DrainLocked(feed)) layer_view::Release();
    } else if (!backBuffer) {
        feed.layerViewWhy = "no_back_buffer";
    } else {
        layer_view::Inputs in;
        in.view = view;
        in.opacityPercent = feed.switches.layerViewOpacity;
        const D3D12_RESOURCE_DESC desc = backBuffer->GetDesc();
        in.encoding = live_policy::ViewEncodingFor(desc.Format, Hdr10Space(feed.chain));
        in.backBuffer = backBuffer;
        in.backBufferState = D3D12_RESOURCE_STATE_PRESENT;
        if (composed) {
            in.depth = frame.screenDepth ? frame.screenDepth : frame.depth;
            in.motion = frame.screenMotion ? frame.screenMotion : frame.motion;
            in.feedWidth = frame.width;
            in.feedHeight = frame.height;
            in.sceneDepth = frame.sceneDepth;
            in.reversedKnown = frame.reversedKnown;
            in.reversed = frame.reversed;
        }
        in.slot = feed.listSlot;
        in.frame = feed.frame;
        layer_view::Outcome outcome;
        feed.layerViewDrawn = layer_view::Record(feed.device.Get(), feed.list.Get(), in, outcome);
        feed.layerViewWhy = outcome.why ? outcome.why : "";
        if (feed.layerViewDrawn && feed.seat == Seat::eDlssg && feed.switches.layerViewHudless && outcome.before) {
            if (!frame.hudless) {
                frame.hudless = outcome.before;
                frame.hudlessState = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            frame.ui = nullptr;
            frame.uiState = 0;
            feed.layerViewSteady = true;
        }
        if (feed.layerViewDrawn && (view != feed.layerViewLogged || !feed.layerViewDrawnLogged))
            Log(L"layer view %ls drawn over the %ux%u frame (format %u, %hs, opacity %u%%), depth=%hs motion=%hs at %ux%u; %hs",
                live_policy::LayerViewKey(view), unsigned(desc.Width), desc.Height, unsigned(desc.Format),
                live_policy::ViewEncodingName(in.encoding), view == live_policy::LayerView::eGrid ? 100u : feed.switches.layerViewOpacity,
                LayerDepthName(frame, composed), LayerMotionName(frame, composed), in.feedWidth, in.feedHeight,
                feed.layerViewSteady ? "DLSS-G gets the frame from before it as its HUD-less image: the view stands still in generated frames"
                : feed.seat == Seat::eDlssg ? "DLSS-G generates the view with the frame (LayerViewHudless=0)"
                : "the frame generator generates the view with the frame");
    }
    if (view == feed.layerViewLogged && feed.layerViewDrawn == feed.layerViewDrawnLogged
        && !strcmp(feed.layerViewWhy, feed.layerViewWhyLogged))
        return;
    if (view == live_policy::LayerView::eOff)
        Log(L"layer view off; its frame copies are let go");
    else if (!feed.layerViewDrawn)
        Log(L"layer view %ls not drawn: %hs", live_policy::LayerViewKey(view), feed.layerViewWhy);
    feed.layerViewLogged = view;
    feed.layerViewDrawnLogged = feed.layerViewDrawn;
    feed.layerViewWhyLogged = feed.layerViewWhy;
}

// A present of OptiScaler's FG swap chain (live::opti::Frame): the image it shows, and the frame handed over.
struct OptiIo
{
    ID3D12Resource* backBuffer = nullptr;      // in PRESENT
    OptiFgFrame* out = nullptr;
    bool given = false;                        // `out` holds this present's inputs
};

// The feed's frame into OptiScaler's (optiscaler_plugin.h OptiFgFrame): the textures the generator reads (the copies
// that lie as the presented image does when there are such), the synthetic camera, and the fitted camera motion as
// the DLSS-G seat sends it (camera_matrix.h). Generation is asked for after kOptiFramesBeforeOn presents in a row had
// inputs (live_policy::OptiGenerate). False: no textures this present (nothing composed).
bool FillOptiLocked(Feed& feed, bool composed, const live_policy::FeedDecision& decision, const FeedFrame& frame,
    OptiIo& io) noexcept
{
    const bool textures = composed && frame.depth && frame.motion && frame.width && frame.height;
    const bool generate = feed.optiGenerate.Update(textures && decision.generate && !feed.optiWithoutFg);
    if (!textures || !io.out) return false;
    OptiFgFrame& out = *io.out;
    const uint32_t size = out.size;
    out = OptiFgFrame{};
    out.size = size;
    const bool screen = frame.screenDepth && frame.screenMotion;
    const uint32_t state = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    out.depth = {screen ? frame.screenDepth : frame.depth, state, frame.width, frame.height};
    out.motion = {screen ? frame.screenMotion : frame.motion, state, frame.width, frame.height};
    // Pixels at the textures' size already, current to previous, +X right, +Y down.
    out.motionScaleX = out.motionScaleY = 1.0f;
    out.jitterX = frame.jitterX;
    out.jitterY = screen ? -frame.jitterY : frame.jitterY;
    const bool inverted = frame.reversedKnown && frame.reversed;
    if (generate) out.flags |= OptiFgFrame_Generate;
    if (frame.reset) out.flags |= OptiFgFrame_Reset;
    if (inverted) out.flags |= OptiFgFrame_InvertedDepth;
    out.cameraNear = camera_matrix::kNear;
    out.cameraFar = camera_matrix::kFar;
    // The vertical field of view: GeneratorFov when the player set one (camfov.1), else a Unity game's own main camera's
    // (floor.1, FeedFrame::generatorFov), else (optigaps.1) the estimate from the turns of the fits, as the DLSS-G seat
    // makes it (GeneratorFov=auto), else the stand-in.
    const float aspect = feed.height ? float(feed.width) / float(feed.height) : 1.0f;
    if (frame.cameraKnown && (!feed.optiLensLastSet || std::memcmp(feed.optiLensLast, frame.camera, sizeof(feed.optiLensLast)))) {
        std::memcpy(feed.optiLensLast, frame.camera, sizeof(feed.optiLensLast));
        feed.optiLensLastSet = true;
        feed.optiLens.Add(live_policy::SampleLens(frame.camera, inverted, double(aspect)));
    }
    const bool fovKnown = frame.generatorFov > 0.0f;
    const bool estimated = !fovKnown && frame.generatorFov < 0.0f && feed.optiLens.Known();
    const float fov = fovKnown ? frame.generatorFov : estimated ? float(feed.optiLens.FovY()) : camera_matrix::kVerticalFov;
    feed.optiFovRadians = fov;
    feed.optiFovDegrees = float(double(fov) * 180.0 / 3.14159265358979323846);
    feed.optiFovSource = fovKnown ? (frame.generatorFovGame ? "game" : "set") : estimated ? "estimate" : "stand-in";
    out.cameraVerticalFov = fov;
    out.cameraAspect = aspect;
    if (frame.cameraKnown && camera_matrix::FittedCamera(frame.camera, screen, out.clipToPrevClip, out.prevClipToClip)) {
        out.flags |= OptiFgFrame_CameraMotion;
        ++feed.optiFitted;
        feed.optiAgeSum += frame.cameraAge;
        ++feed.optiAgeCount;
        if (frame.cameraAge > feed.optiAgeMax) feed.optiAgeMax = frame.cameraAge;
    } else {
        ++feed.optiStill;
        const char* const why = frame.cameraWhy ? frame.cameraWhy : "";
        if (!strcmp(why, "not_running")) ++feed.optiNotRunning;
        else if (!strcmp(why, "no_fit")) ++feed.optiNoFit;
        else if (!strcmp(why, "too_old")) ++feed.optiTooOld;
        else ++feed.optiOtherWhy;   // GeneratorCamera=0, or a fit with no inverse
    }
    if (frame.cameraSolved) ++feed.optiSolved;
    if (camera_matrix::Projection(out.cameraAspect, fov, inverted, out.viewToClip, out.clipToView)) out.flags |= OptiFgFrame_Projection;
    ++feed.optiGiven;
    if (generate) ++feed.optiGenerated;
    return true;
}

void SceneEventOptiLocked(Feed& feed) noexcept;

// mipbias.1: the texture mip bias for what the game binds or makes from the next frame on (mip_bias_policy.h), settled
// over frames, handed to the observer of the game's API, and shown in the status. `gameUpscaler`: the game's own
// upscaler call hands its frame over.
void MipBiasLocked(Feed& feed, const DlssOutcome& dlss, bool gameUpscaler, Status& status) noexcept
{
    using live_policy::DlssQuality;
    mip_bias::Inputs in;
    in.setting = feed.switches.mipBias;
    in.dlssRunning = dlss.step.state == live_policy::DlssState::eRunning;
    in.upscaling = dlss.step.quality == DlssQuality::eQuality || dlss.step.quality == DlssQuality::eBalanced
        || dlss.step.quality == DlssQuality::ePerformance || dlss.step.quality == DlssQuality::eUltraPerformance;
    in.renderWidth = dlss.renderWidth;
    in.renderHeight = dlss.renderHeight;
    in.outputWidth = dlss.outputWidth;
    in.outputHeight = dlss.outputHeight;
    in.optiScaler = feed.opti || feed.seat == Seat::eOptiScaler;
    in.gameUpscaler = gameUpscaler;
    in.unreal = feed.unreal;
    const mip_bias::Decision wanted = mip_bias::Decide(in);
    const int32_t centi = feed.mipBias.Update(wanted.centi);
    const bool d3d11 = Observes11(feed);
    if (d3d11) live11::SetMipBias(centi);
    else live12::SetMipBias(centi);
    status.mipBiasSetting = feed.switches.mipBias;
    status.mipBiasCenti = centi;
    status.mipBiasWanted = wanted.centi;
    status.mipBiasWhy = mip_bias::WhyName(wanted.why);
    status.mipBiasD3D12 = !d3d11;
    status.mipBiasHooked = d3d11 ? live11::MipBiasHooked() : live12::MipBiasHooked();
    if ((centi != feed.mipBiasLogged || wanted.why != feed.mipBiasWhyLogged) && feed.mipBiasLogLines < kDlssLogLines) {
        ++feed.mipBiasLogLines;
        char value[16]{}, setting[16]{};
        mip_bias::CentiText(centi, value, sizeof(value));
        mip_bias::SettingText(feed.switches.mipBias, setting, sizeof(setting));
        Log(L"mip bias %hs (%hs, setting %hs) DLSS %hs %ux%u -> %ux%u, %hs observer%hs", value, mip_bias::WhyName(wanted.why), setting,
            live_policy::DlssQualityName(dlss.step.quality), dlss.renderWidth, dlss.renderHeight, dlss.outputWidth, dlss.outputHeight,
            d3d11 ? "DirectX 11" : "DirectX 12", feed.mipBiasLogLines == kDlssLogLines ? "; further changes are not logged" : "");
        feed.mipBiasLogged = centi;
        feed.mipBiasWhyLogged = wanted.why;
    }
}

// `opti`: a present of OptiScaler's FG swap chain, whose image comes in with it and whose frame goes out through it.
void RunFrameLocked(Feed& feed, OptiIo* opti = nullptr) noexcept
{
    const auto& settings = Config();
    ++feed.frame;
    feed.pace.Present(GetTickCount64());
    const uint64_t spanNow = cost::Now(), spanOwn = cost::Total();
    if (feed.spanAt) feed.spans.Add(cost::Milliseconds(spanNow - feed.spanAt), cost::Milliseconds(spanOwn - feed.spanOwn));
    feed.spanAt = spanNow;
    feed.spanOwn = spanOwn;
    feed.gameCallsLastFrame = feed.gameCallsFrame;
    feed.gameCallsFrame = 0;
    RefreshSwitchesLocked(feed);
    // V1.8.1: a Vulkan game's upscaler inputs come with the present's capture (vulkan_front.h), not from a call here. The
    // game's own upscaler ran on them, so the frame counts as one of a game that hands its inputs over.
    if (feed.vulkan && settings.gameInputs) {
        SceneCapture handed{};
        if (bridge::Capture(handed) && handed.gameInput) {
            feed.gameFrame = feed.frame;
            feed.gameRuntime = handed.gameInput;
            feed.gameCallsLastFrame = 1;
            if (feed.gameCalls++ == 0)
                Log(L"game inputs: the game's %hs call on Vulkan feeds the generator (depth %ux%u reversed=%d/%d, vectors %ux%u format %u "
                    L"scale %.4f/%.4f); its own upscaler keeps running", game_inputs::RuntimeName(game_inputs::Runtime(handed.gameInput)),
                    handed.depthWidth, handed.depthHeight, handed.reversedKnown, handed.reversed, handed.velocityWidth,
                    handed.velocityHeight, unsigned(handed.velocityFormat), double(handed.gameScaleX), double(handed.gameScaleY));
        }
    }
    // floor.2: DLSS at the scene event (or at Unreal's anti-aliasing pass) given up (SceneShownLocked) is tried again,
    // once a frame: for another mode in the menu, another camera under the scene event, or after a wait. Here and not
    // in the event itself, which an Unreal game stops calling while it is given up.
    if ((feed.bridged || OptiUpscales(feed)) && feed.sceneGiveUp.Off()) {
        if (const char* const why = feed.sceneGiveUp.Retry(ModeLocked(feed), unity_screen::SceneCameras())) {
            feed.sceneMissLogged = false;
            feed.dlss.Stop();
            Log(L"scene event: DLSS at the scene event tried again (%hs; retry %u, given up %u times so far)", why,
                feed.sceneGiveUp.Retries(), feed.sceneGiveUp.GivenUp());
        }
    }
    // V1.8: a game that hands its inputs over (game_inputs.h) runs its own anti-aliasing and effects, which DLSS takes the
    // place of at its upscaler's call: the observers leave its passes alone, no DLSS runs on its finished frame, and
    // its resolution is its own.
    // optigaps.1: on OptiScaler's route the game's own upscaler, run through OptiScaler, is such a game's call.
    const bool gameRecent = (settings.gameInputs && feed.gameFrame && feed.frame >= feed.gameFrame
        && feed.frame - feed.gameFrame < kGameRecentFrames) || OptiGameUpscales(feed);
    // The game's motion blur is left out of the picture, and its temporal anti-aliasing while DLSS runs (DLSS does that
    // work). Both stay on in the game's settings: engines draw the motion vectors for them.
    // DLSS waiting only on that (alpha.32: it no longer runs on top of the game's anti-aliasing) asks for it too.
    const bool dlssAsked = feed.switches.dlss && DlssCarried(feed) && !gameRecent && feed.dlssRefused < kDlssRefusals;
    const bool takeTaa = dlssAsked && !feed.switches.gameTaa && (feed.dlss.Running() || feed.dlss.WaitsOnGameTaa());
    if (Observes11(feed))
        live11::SetGameEffects(!feed.switches.gameMotionBlur && !gameRecent, takeTaa);
    // A live engine callback owns the scene when available. Otherwise a generic TAA event
    // needs a stable link to the image the player sees and the current frame's jitter.
    const bool taaEvent = Observes11(feed) && dlssAsked && !feed.switches.gameTaa
        && ModeLocked(feed) != live_policy::DlssMode::eGame && (feed.unreal ? !feed.sceneGiveUp.Off() : !feed.eventAsked);
    if (Observes11(feed))
        live11::SetTaaEvent(taaEvent, !feed.unreal, feed.bridged || (feed.optiD3D11 && OptiUpscales(feed)), feed.bridged);
    // A DirectX 12 game (d3d12taa.1): its passes are judged while DLSS is asked for, its anti-aliasing pass is left
    // out as the DirectX 11 one is, and DLSS takes its place on the game's list while a DLSS mode is picked (any
    // engine: the pass is found by how it is wired). Not on OptiScaler's D3D11 route, which has no D3D12 observer.
    if (!Observes11(feed)) {
        const bool built = feed.builtFrame && feed.frame < feed.builtFrame + kGameRecentFrames;
        live12::SetGameEffects(dlssAsked || !gameRecent || built, takeTaa);
        const bool event12 = !feed.ngx && dlssAsked && !feed.switches.gameTaa && ModeLocked(feed) != live_policy::DlssMode::eGame;
        live12::SetTaaEvent(event12);
        // V1.8.1: the picked mode's size, as on DirectX 11 below, but set only while DLSS is seen to take the pass and only
        // over a value that says what the scene renders at.
        if (feed.unreal && !feed.ngx) {
            const double scale = live_policy::DlssModeScale(ModeLocked(feed));
            // indiefix.2: a value of 0 or less, found through the game's own record, is Unreal Engine 5's "the project's
            // default": it says nothing of the size, and is the right one all the same.
            const unreal_cvars::Status cvars = unreal_cvars::Snapshot();
            const float percent = cvars.screenPercentage;
            const bool fits = live_policy::ScreenPercentageFits(percent, feed.taa12Width, feed.width)
                || (cvars.found && cvars.exact && percent <= 0.0f && feed.taa12Width);
            const bool asked = event12 && scale > 0.0 && scale < 1.0;
            const bool on = feed.unrealScale.Update(asked, fits, feed.frame, feed.taa12Frame, feed.taa12Run);
            if (asked && !on && !fits && feed.taa12Run >= live_policy::UnrealScale::kTaken && !feed.unrealScaleRefused) {
                feed.unrealScaleRefused = true;
                Log(L"unreal (DirectX 12): the screen percentage found (%.3f) is not what the scene renders at (%u of %u wide): it is "
                    L"left alone, and the game's own resolution setting decides", double(percent), feed.taa12Width, feed.width);
            }
            // unrealup.1: a pass that works at the scene's size gives DLSS nothing to upscale into. Temporal upsampling is
            // set first, at the game's own percentage; the picked mode's follows once DLSS has the pass.
            const bool was = feed.unrealUpsample.on;
            const bool upsample = feed.unrealUpsample.Update(event12, unreal_cvars::Snapshot().found
                && live_policy::ScreenPercentageFits(percent, feed.taa12SceneWidth, feed.width));
            if (upsample != was && event12)
                Log(upsample ? L"unreal (DirectX 12): the game's anti-aliasing works at the scene's size (%u of %u wide, r.ScreenPercentage "
                        L"%.3f): temporal upsampling is set, so that DLSS can take its place (try %u)"
                    : L"unreal (DirectX 12): DLSS did not get the pass with temporal upsampling set (%u of %u wide, r.ScreenPercentage "
                        L"%.3f): the game's own setting is back (try %u)", feed.taa12SceneWidth, feed.width, double(percent),
                    feed.unrealUpsample.attempts);
            unreal_cvars::Want(on || upsample, on ? float(scale * 100.0) : upsample ? unreal_cvars::kGamesOwn : 100.0f);
        }
    }
    // Unreal Engine's view buffer read at the anti-aliasing pass (ue4view.1): its exact camera offset and camera.
    // optigaps.1: the DirectX 11 observer behind the bridge and on OptiScaler's DirectX 11 route alike.
    if (Observes11(feed)) live11::SetViewRead(feed.switches.unrealView);
    // The game's camera read at the scene's depth draws (unityview.1; gamecam.1: any engine), on both observers.
    if (Observes11(feed)) live11::SetCameraRead(feed.switches.cameraRead);
    else live12::SetCameraRead(feed.switches.cameraRead);
    // gamecam.1: and its offset is given to DLSS at the anti-aliasing pass only while it is trusted.
    if (Observes11(feed)) live11::SetCameraTrusted(feed.cameraTrust.Trusted(feed.frame));
    else live12::SetCameraTrusted(feed.cameraTrust.Trusted(feed.frame));
    // The engine renders at the size the resolution plan settled on (the picked mode's, DLAA's until the vectors are
    // proven) and upsamples in its compute anti-aliasing pass; the game's own values come back when the event goes
    // (alpha.30, unreal_cvars.h). optigaps.1: on OptiScaler's route at its menu's ratio (ModeLocked's scale).
    if (Observes11(feed) && feed.unreal) {
        double optiScale = 0.0;
        const bool optiRatio = OptiUpscales(feed) && ModeLocked(feed, &optiScale) == feed.resolution.mode && optiScale > 0.0;
        const double scale = optiRatio ? optiScale : live_policy::DlssModeScale(feed.resolution.mode);
        unreal_cvars::Want(taaEvent, scale > 0.0 ? float(scale * 100.0) : 100.0f);
    }
    // gameprofile.4: Creation Engine renders at the mode's size through its own dynamic resolution. Nothing of its own
    // fills the screen from that on PC, so it is asked only while its anti-aliasing pass is seen to be filled in by DLSS
    // (or stretched, for the frames DLSS does not run on), and gets its own size back with the first frame it is not: in
    // a menu that switches the pass off, say.
    if (feed.bridged && !feed.unreal) {
        feed.creation = creation_screen::Found();
        live11::SetCameraOffset(feed.creation ? &creation_screen::Offset : nullptr);
        live11::SetWholeParts(feed.creation ? feed.width : 0, feed.creation ? feed.height : 0);
        if (feed.creation) {
            const uint64_t passes = bridge::DirectPasses();
            const double scale = creation_policy::PartScale(live_policy::DlssModeScale(feed.resolution.mode), feed.width, feed.height);
            const bool on = feed.creationScale.Update(taaEvent && !feed.sceneGiveUp.Off() && scale > 0.0,
                passes != feed.directPasses, feed.dlss.Running());
            feed.directPasses = passes;
            creation_screen::Want(on ? float(scale) : 0.0f);
        }
    }
    // The frame about to be presented. Its size is the chain's size now: a chain resized without a call the menu's
    // proxy saw (a generator's own chain beneath it) is followed here.
    ComPtr<ID3D12Resource> color;
    if (opti) color = opti->backBuffer;
    else if (feed.ngx && feed.optiD3D11) {
        SceneColor present{};
        if (live_opti::BeginPresent11(present)) color = present.texture;
    }
    else if (FAILED(feed.chain3->GetBuffer(feed.chain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&color)))) color.Reset();
    if (!color) {
        BreakHistoryLocked(feed);
        if (feed.seat == Seat::eDlssg) seat_dlssg::BeforePresent(nullptr, nullptr);
        return;
    }
    if (!Observes11(feed)) live12::PresentedTexture(color.Get());
    {
        const D3D12_RESOURCE_DESC colorDesc = color->GetDesc();
        const uint32_t width = uint32_t(colorDesc.Width), height = colorDesc.Height;
        if (width && height && (width != feed.width || height != feed.height)) {
            Log(L"chain is %ux%u now (was %ux%u)", width, height, feed.width, feed.height);
            feed.width = width;
            feed.height = height;
            if (feed.optiD3D11) live_opti::Resized11(width, height);
            else if (!feed.bridged) live12::Resized(width, height);
            if (feed.seat == Seat::eDlssg) seat_dlssg::Resized(width, height);
            BreakHistoryLocked(feed);
        }
    }

    // This frame's composition and DLSS when its scene event made them already.
    Prepared prepared;
    const bool early = feed.prepared.valid && feed.prepared.number == feed.frame;
    if (early) prepared = feed.prepared;
    feed.prepared = Prepared{};

    // The proxy may stretch on another queue. Do not touch its source or destination unless that work
    // precedes ours. Check before opening a list or handing any borrowed textures to the generator.
    const bool copied = !feed.bridged && !feed.optiD3D11 && SameChain(feed.presentImageChain, feed.chain);
    const bool stretch = copied && feed.presentImage.texture && feed.presentImage.width && feed.presentImage.height;
    if (copied && (!feed.presentImage.ready || !feed.presentImage.readyValue
        || feed.presentImage.ready->GetCompletedValue() == UINT64_MAX
        || FAILED(feed.queue->Wait(feed.presentImage.ready, feed.presentImage.readyValue)))) {
        BreakHistoryLocked(feed);
        if (feed.seat == Seat::eDlssg) seat_dlssg::BeforePresent(nullptr, nullptr);
        return;
    }

    // A list of the feed's own; a frame whose turn finds its allocator still in use goes out as the game made it (or
    // as its scene event left it).
    if (!OpenListLocked(feed)) {
        ++feed.skippedBusy;
        if (!early) {
            compose::ResetHistory();   // the image the audit stored is not the next frame's previous one any more
            feed.dlss.Stop();          // and DLSS misses a frame: its next run starts again
        }
        PlanJitterLocked(feed, early ? &prepared.dlss : nullptr);
        // The scene event's evaluation tagged the frame already; nothing has to be recorded for the present.
        if (feed.seat == Seat::eDlssg) seat_dlssg::BeforePresent(nullptr,
            early && prepared.dlss.evaluated && feed.switches.frameGeneration ? &prepared.frame : nullptr, !feed.switches.frameGeneration);
        // The scene event composed and submitted this frame already; without it OptiScaler hears nothing this present.
        if (feed.seat == Seat::eOptiScaler && opti)
            opti->given = early && !prepared.holdOptiDepth
                && FillOptiLocked(feed, prepared.composed, prepared.decision, prepared.frame, *opti);
        return;
    }

    // V1.8: a frame generation of the game's taken over (game_inputs::Present): the interface it asked to have put over
    // each frame goes over this one now, and its inputs, HUD-less image and switch come with it.
    game_inputs::FgFrame fg;
    const bool taken = settings.gameInputs && game_inputs::Present(feed.chain, feed.list.Get(), fg);
    ID3D12Resource* hudless = nullptr;
    uint32_t hudlessState = 0;
    if (taken) {
        feed.gameFrame = feed.frame;
        ++feed.gameFgFrames;
        if (!feed.gameFgSeen || fg.enabled != feed.gameFgOn)
            Log(L"the game's %hs frame generation (taken over) is %ls: DLSS-G %ls", game_inputs::RuntimeName(fg.runtime),
                fg.enabled ? L"on" : L"off", fg.enabled ? L"generates" : L"is held off");
        feed.gameFgSeen = true;
        feed.gameFgOn = fg.enabled;
        if (color) ComposeInterfaceLocked(feed, fg, color.Get(), hudless, hudlessState);
    }

    if (!early && taken && fg.inputs) {
        // The frame generator's own inputs, copied as the game handed them over; no DLSS on the finished frame.
        const SceneCapture given = CaptureOfFg(feed, fg);
        PrepareLocked(feed, prepared, feed.frame, color.Get(), nullptr, nullptr, &given);
        if (!feed.bridged) {
            SceneCapture unused{};
            live12::Capture(feed.list.Get(), unused);
        }
    } else if (!early) {
        // A bridged game set to a smaller size than its window: the image it presented, at its own size.
        SceneColor image{};
        bool scaled = feed.bridged && bridge::Color(image) && image.texture && image.width && image.height;
        // optigaps.1: OptiScaler's DirectX 11 FG chain kept at the window's size: the game's frame at its own size
        // (OptiScaler stretched it over the chain's buffer already; DLSS writes over that).
        if (!scaled && feed.optiD3D11 && !feed.ngx) scaled = live_opti::Color11(image) && image.texture && image.width && image.height;
        // d3d12dlss.1: a DirectX 12 chain at its display's size: the game's frame, at the game's size (the menu's proxy
        // stretched it over the chain's buffer already; DLSS writes over that). optigaps.1: OptiScaler's chain under the
        // proxy is named through another of its interfaces.
        if (stretch) {
            image = feed.presentImage;
            scaled = true;
        }
        // V1.8: a game that hands its inputs over gets no DLSS on its finished frame (its upscaler's call is DLSS's place).
        PrepareLocked(feed, prepared, feed.frame, color.Get(), scaled ? &image : nullptr, gameRecent ? nullptr : color.Get());
    }
    // A frame whose anti-aliasing pass DLSS took the place of (d3d12taa.1), or that was made at the game's upscaler call
    // (V1.8), still has the observer's part of the present recorded: the pass's constants on their way back, and which
    // list and thread are the feed's.
    SceneCapture presentCapture{};
    if (early && (prepared.taa12 || prepared.game) && !feed.bridged && !feed.optiD3D11)
        live12::Capture(feed.list.Get(), presentCapture);
    if (early && !taken && !stretch && !prepared.game && !gameRecent && feed.seat == Seat::eDlssg) {
        // The earlier scene event precedes the interface. Consult the
        // present-time capture for the layer only, leaving its depth,
        // camera, jitter and motion tied to that earlier render.
        if (feed.bridged) bridge::Capture(presentCapture);
        layers::Detector::Pair pair;
        if (auto* layer = BeforeInterfaceLocked(feed,color.Get(),presentCapture,false,pair)) {
            prepared.frame.hudless = layer;
            prepared.frame.hudlessState = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
    const SceneCapture& capture = prepared.capture;
    const live_policy::FeedDecision& decision = prepared.decision;
    FeedFrame& frame = prepared.frame;
    const bool composed = prepared.composed;
    const DlssOutcome& dlss = prepared.dlss;
    // DLSS of a scene event whose image did not reach the screen: the next frame is not jittered (the game's own
    // image, which is what showed, would shake with it).
    DlssOutcome jitterFrom = dlss;
    if (early && prepared.scene && dlss.evaluated && !SceneShownLocked(feed)) jitterFrom.evaluated = false;
    PlanJitterLocked(feed, &jitterFrom);
    // OptiScaler's route without its upscaler has no DLSS and no resolution to ask for; a Unity game still gets its scene
    // event. With it (optiupscale.1) the menu's DLSS mode is asked for as on the feed's own chains.
    if (color && feed.opti && (!OptiUpscales(feed) || gameRecent)) {
        if (feed.optiD3D11) {
            live11::SetScaleDraw(nullptr);
            unity_screen::ReleaseUrp(feed.window);
        }
        SceneEventOptiLocked(feed);
    }
    else if (color && !gameRecent) ResolutionLocked(feed, dlss, prepared);
    else if (feed.bridged && gameRecent) {
        // urpdirect.1: the game's own upscaler decides its size and brings its vectors.
        live11::SetScaleDraw(nullptr);
        unity_screen::ReleaseUrp(feed.window);
    }
    UnityCameraLocked(feed);
    // V1.8: a taken-over frame generation's HUD-less image and interface go to DLSS-G with the frame, and its switch
    // decides whether DLSS-G generates.
    if (taken) {
        frame.hudless = hudless;
        frame.hudlessState = hudlessState;
        frame.ui = fg.ui.texture;
        frame.uiState = fg.ui.textureState;
    }
    // layerview.1: the depth and vectors the generator gets, drawn over the frame when the menu asks for it.
    if (!feed.ngx) LayerViewLocked(feed, color.Get(), frame, composed);
    // MFG Unlock 2.1.0: and the menu's switch, for DLSS or DLAA alone.
    const bool generationOff = feed.seat == Seat::eDlssg && !feed.switches.frameGeneration;
    const bool generate = composed && decision.generate && (!taken || fg.enabled) && !generationOff;
    frame.reset = frame.reset || feed.resetGenerator;
    bool tagged = false;
#if MFG_UNLOCK_XESS
    uint64_t sceneSubmission = 0;
#endif
    if (feed.seat == Seat::eDlssg) {
        seat_dlssg::BeforePresent(feed.list.Get(), generate ? &frame : nullptr, generationOff);
        tagged = generate;
    }
    else if (feed.seat == Seat::eOptiScaler && opti) {
        auto next = decision;
        next.generate = generate;
        // The host evaluates depth flags even for a non-generating frame with textures.
        // Withhold the whole pair when direction has not been confirmed.
        opti->given = !prepared.holdOptiDepth && FillOptiLocked(feed, composed, next, frame, *opti);
        tagged = opti->given && (opti->out->flags & OptiFgFrame_Generate) != 0;
    }
#if MFG_UNLOCK_XESS
    else if (feed.seat == Seat::eXemfg && generate) {
        const auto result = xess_d3d12::TagSceneFrame(feed.list.Get(), frame, sceneSubmission);
        tagged = result == xess_d3d12::SceneTag::eTagged;
        feed.yielded = result == xess_d3d12::SceneTag::eYielded ? feed.yielded + 1 : 0;
    }
#endif
    // An evaluation on the game's list (d3d12taa.1) ran before this list on the same queue: this fence covers it too.
    if (!SubmitLocked(feed, dlss.evaluated && (!early || prepared.taa12 || prepared.game))) {
        if (opti) opti->given = false;
#if MFG_UNLOCK_XESS
        xess_d3d12::CancelSceneFrame(sceneSubmission);
#endif
        if (feed.seat == Seat::eDlssg) seat_dlssg::SubmissionFailed();
        BreakHistoryLocked(feed);
        return;
    }
    feed.ngxCopyBack = feed.ngx && feed.optiD3D11 && !early && dlss.evaluated;
    feed.resetGenerator = !tagged;
    if (tagged) ++feed.fed;
    color.Reset();   // nothing of the chain's is held across the present

    Status status;
    status.wanted = true;
    status.state = decision.state;
    status.seat = feed.seat;
    status.seatWhy = live_policy::SeatName(feed.seat);
    status.bridged = feed.bridged;
    status.vulkan = feed.vulkan;
    status.depth = frame.sceneDepth;
    status.depthEmpty = feed.flat;
    status.reversedKnown = capture.reversedKnown;
    status.reversed = capture.reversed;
    // What was written: the picture camera's motion only on a frame the composer ran it on (its first frame, and one
    // whose image it cannot read, keep zero vectors).
    status.motion = !composed ? live_policy::MotionSource::eNone
        : frame.sceneMotion ? live_policy::MotionSource::eVelocity
        : decision.motion == live_policy::MotionSource::ePicture && !frame.pictureMotion ? live_policy::MotionSource::eZero
        : decision.motion;
    status.audit = feed.audit.State();
    status.auditPairs = feed.audit.Pairs();
    status.auditRatio = feed.audit.BestRatio();
    if (feed.hypothesisCount)
        live_policy::DescribeHypothesis(feed.hypotheses[feed.audit.Best()], status.decoding, std::size(status.decoding));
    status.width = frame.width;
    status.height = frame.height;
    status.fedFrames = feed.fed;
    status.dlss = dlss.step.state;
    status.dlssQuality = dlss.step.quality;
    status.dlssWhy = dlss.step.why ? dlss.step.why : "";
    status.dlssMotion = dlss.motion;
    status.dlssRenderWidth = dlss.renderWidth;
    status.dlssRenderHeight = dlss.renderHeight;
    status.dlssOutputWidth = dlss.outputWidth;
    status.dlssOutputHeight = dlss.outputHeight;
    status.dlssFrames = feed.dlssFrames;
    status.dlssSwitch = feed.switches.dlss;
    status.frameGenerationSwitch = feed.switches.frameGeneration;
    status.jitterSwitch = feed.switches.jitter;
    status.gameSpeedFps = feed.bridged && !feed.vulkan ? creation_screen::SpeedFps() : 0;
    status.gameSpeedSwitch = feed.switches.gameSpeed;
    status.gameSpeedMod = creation_screen::SpeedMod();
    status.jitter = capture.jittered;
    status.jitterGivenUp = !feed.dlss.JitterAllowed();
    status.dlssMode = feed.switches.dlssMode;
    status.resolutionWhy = feed.resolution.why ? feed.resolution.why : "";
    status.engineResolution = unity_screen::Detect() != unity_screen::Runtime::eNone || feed.unreal || feed.creation
        || fromsoft_screen::Detect() || ue3_screen::Detect();
    if (feed.scaleRecovery.blocked) status.resolutionWhy = "unity_color_missing_native_fallback";
    status.resolutionWidth = feed.resolution.width;
    status.resolutionHeight = feed.resolution.height;
    status.unityRuntime = status.dlssMode != live_policy::DlssMode::eGame
        && unity_screen::Detect() != unity_screen::Runtime::eNone;
    // fromsoftres.1: the engine route's reason where Unity is not the engine ("" until FromSoftware's engine was asked about).
    status.unityWhy = unity_screen::Detect() != unity_screen::Runtime::eNone ? unity_screen::Last().why
        : ue3_screen::Detected() ? ue3_screen::LastWhy() : fromsoft_screen::LastWhy();
    status.gameInput = composed ? capture.gameInput : 0;
    // The game's own setting decides the size while its calls feed the generator (ResolutionLocked is skipped then).
    status.gameResolution = !gameRecent ? 0u : feed.gameRuntime ? feed.gameRuntime : taken ? uint32_t(fg.runtime) : 0u;
    status.gameCalls = feed.gameCalls;
    status.gameReplaced = feed.gameReplaced;
    status.gameFrameGeneration = taken ? uint32_t(fg.runtime) : 0;
    status.gameFrameGenerationOn = taken && fg.enabled;
    status.layerView = feed.switches.layerView;
    status.layerViewOpacity = feed.switches.layerViewOpacity;
    status.layerViewDrawn = feed.layerViewDrawn;
    status.layerViewSteady = feed.layerViewSteady;
    status.layerViewWhy = feed.layerViewWhy;
    if (feed.opti) {
        const char* const upscaler = live_opti::UpscalerName();
        snprintf(status.optiUpscaler, sizeof(status.optiUpscaler), "%s", upscaler ? upscaler : "");
        status.optiUpscalerOffered = OptiUpscales(feed);
        status.optiDlssMode = feed.switches.optiDlssMode;
        status.optiRatio = feed.optiRatio.Taken();
        status.optiD3D11 = feed.optiD3D11;
        status.optiGameUpscales = OptiGameUpscales(feed);
        status.optiWithoutFg = feed.optiWithoutFg;
        status.optiOutputAtWindow = OptiOutputAtWindow(feed) || OptiScaledChain(feed);
        status.generatorFovDegrees = feed.optiFovDegrees;
        status.generatorFovSource = feed.optiFovSource;
    }
    MipBiasLocked(feed, dlss, gameRecent || status.gameInput != 0, status);
    SetStatus(feed, status);

    // globalfix.1: a frame a running DLSS rode through (live_policy::kDlssHoldFrames) is no change of state; the status
    // line counts them (held=).
    const bool held = dlss.step.state == live_policy::DlssState::eRunning && !strncmp(status.dlssWhy, "held_", 5);
    if (!held && (dlss.step.state != feed.dlssLogged || strcmp(status.dlssWhy, feed.dlssWhyLogged))
        && feed.dlssLogLines < kDlssLogLines) {
        ++feed.dlssLogLines;
        Log(L"dlss %hs -> %hs (%hs) quality=%hs %ux%u -> %ux%u depth=%ux%u jitter=(%.3f,%.3f)%hs",
            live_policy::DlssStateName(feed.dlssLogged), live_policy::DlssStateName(dlss.step.state),
            *status.dlssWhy ? status.dlssWhy : "-", live_policy::DlssQualityName(dlss.step.quality), dlss.renderWidth,
            dlss.renderHeight, dlss.outputWidth, dlss.outputHeight, frame.width, frame.height, frame.jitterX, frame.jitterY,
            feed.dlssLogLines == kDlssLogLines ? "; further changes are not logged" : "");
        feed.dlssLogged = dlss.step.state;
        feed.dlssWhyLogged = status.dlssWhy;
    }
    if (decision.state != feed.stateLogged) {
        Log(L"state %hs -> %hs (motion=%hs generate=%d composed=%d)", live_policy::FeedStateName(feed.stateLogged),
            live_policy::FeedStateName(decision.state), live_policy::MotionSourceName(decision.motion), decision.generate,
            composed);
        feed.stateLogged = decision.state;
    }
    const uint64_t now = GetTickCount64();
    if (settings.trace && now - feed.traceMs >= kTraceMs) {
        feed.traceMs = now;
        Trace(feed, decision, capture, status);
    }
    if (capture.gameCameraKnown) ++feed.gameCameraFrames;
    if (settings.discovery && now - feed.discoveryMs >= kDiscoveryMs) {
        feed.discoveryMs = now;
        DiscoveryLocked(feed, decision, capture, status);
    }
}

// The scene event (bridge::SceneEvent, on the game's render thread before its present): the next frame's composition
// and DLSS, with the camera's image as what the audit compares and DLSS reads, and `target` (the bridge's shared
// texture at the back buffer's size) as where DLSS's image goes. True: DLSS ran, and its list is submitted.
bool SceneDoneLocked(Feed& feed, const SceneColor& scene, ID3D12Resource* target) noexcept
{
    // OptiScaler's route: the frame is composed here whatever the DLSS mode; with OptiScaler's upscaler (optiupscale.1)
    // the scene is upscaled into `target` too, at the ratio OptiScaler's menu asks for (DLAA by default, optiupscale.3),
    // unless that was given up (SceneShownLocked).
    const bool opti = feed.opti && feed.optiD3D11;
    if (!feed.chain || !scene.texture) return false;
    if (!opti && (!feed.bridged || feed.seat != Seat::eDlssg || !target)) return false;
    if (opti && (!OptiUpscales(feed) || ModeLocked(feed) == live_policy::DlssMode::eGame || feed.sceneGiveUp.Off()
            || OptiGameUpscales(feed)))
        target = nullptr;
    RefreshSwitchesLocked(feed);
    // V1.8: a XeSS call of the game's on DirectX 11 (OnGameCall11): the game's resolution is its own, the call is DLSS's
    // place (with GameDlss on; off, the frame is composed and XeSS runs), and its picture is a render texture that may
    // lie upside down.
    const bool game = tGameCall11;
    // The game's own resolution: DLSS stays on the finished frame, at the present.
    if (!opti && !game && feed.switches.dlssMode == live_policy::DlssMode::eGame) return false;
    // Given up (SceneShownLocked); RunFrameLocked tries it again (floor.2). A game's own call is always taken.
    if (!opti && feed.sceneGiveUp.Off() && !game) return false;
    // One per frame: a second event before the present (another camera with the buffer) finds this one made.
    if (feed.prepared.valid && feed.prepared.number == feed.frame + 1) return false;
    if (!OpenListLocked(feed)) return false;
    Prepared prepared;
    SceneColor picture = scene;
    if (game) picture.upsideDown = GameUpsideDownLocked(feed);
    PrepareLocked(feed, prepared, feed.frame + 1, nullptr, &picture, game && !feed.switches.gameDlss ? nullptr : target);
    prepared.scene = true;
    prepared.game = game;
    prepared.valid = true;
    if (!SubmitLocked(feed, prepared.dlss.evaluated)) {
        if (feed.seat == Seat::eDlssg) seat_dlssg::SubmissionFailed();
        BreakHistoryLocked(feed);
        return false;
    }
    feed.prepared = prepared;
    feed.sceneWidth = scene.width;
    feed.sceneHeight = scene.height;
    ++feed.sceneFrames;
    return prepared.dlss.evaluated;
}

bool OnSceneColour(const SceneColor& scene, ID3D12Resource* target) noexcept
{
    try {
        const game_inputs::OwnWork own;   // V1.8: its DLSS is the feed's own
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        return SceneDoneLocked(feed, scene, target);
    } catch (...) { return false; }
}

// unity_screen's scene event, on the game's render thread.
void OnUnitySceneEvent()
{
    // OptiScaler's DirectX 11 route: the event's crossing is live_opti's, with the feed's lock held.
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (feed.chain && feed.optiD3D11) {
            if (!feed.optiSuspended) live_opti::SceneEvent11(&OnSceneColour);
            return;
        }
    } catch (...) { return; }
    bridge::SceneEvent();
}

// d3d12taa.1: a DirectX 12 game's anti-aliasing pass, about to be recorded on its own list (live12::TaaPass), on the
// thread recording it. The next frame's composition and DLSS are recorded there in the pass's place: the picture the
// pass reads is what the audit compares and DLSS reads, the game's depth and vectors are read as the pass reads them,
// and DLSS's image goes into the pass's output. Everything the game records after the pass (its post-processing and
// interface) then works on DLSS's image; the observer puts the list's bindings back. The present uses what was made
// here (Prepared::taa12). DLSS's image is made at the chain's size: a game rendering smaller than its chain (its own
// resolution below the display's) has its pass left out instead, and DLSS upscales the finished frame at the present.
live12::TaaAnswer TaaEventLocked(Feed& feed, const live12::TaaPass& pass) noexcept
{
    ++feed.taaOffered;
    const auto refuse = [&](const char* why) {
        if (strcmp(why, feed.taaRefused)) {
            feed.taaRefused = why;
            Log(L"TAA event (DirectX 12): not taken, %hs (its output %ux%u format %u, the chain %ux%u, its picture %ux%u format %u)", why,
                pass.outputWidth, pass.outputHeight, unsigned(pass.outputViewFormat), feed.width, feed.height, pass.width, pass.height,
                unsigned(pass.pictureFormat));
        }
        return live12::TaaAnswer::eRefused;
    };
    if (!feed.chain || feed.optiSuspended || feed.bridged || !DlssCarried(feed) || !pass.list || !pass.picture || !pass.output || !pass.depth
        || !pass.velocity)
        return refuse("no_chain");
    RefreshSwitchesLocked(feed);
    if (!feed.switches.dlss || feed.switches.gameTaa || ModeLocked(feed) == live_policy::DlssMode::eGame) return refuse("switched_off");
    // One a frame: a second pass before the present finds this one made.
    if (feed.prepared.valid && feed.prepared.number == feed.frame + 1) return refuse("made_this_frame");
    if (pass.outputWidth != feed.width || pass.outputHeight != feed.height) return refuse("output_not_at_chain_size");
    if (!DlssReads(pass.pictureFormat)) return refuse("picture_format");
    // The current OptiScaler input ABI cannot express an offset colour image.
    if (feed.opti && (pass.left || pass.top)) return refuse("taa_colour_origin");
    SceneCapture capture{};
    capture.depth = pass.depth;
    capture.depthRead = live_policy::DepthReadFormat(pass.depthFormat);
    if (capture.depthRead == DXGI_FORMAT_UNKNOWN) return refuse("depth_format");
    capture.depthWidth = pass.depthWidth;
    capture.depthHeight = pass.depthHeight;
    capture.depthLeft = pass.left;
    capture.depthTop = pass.top;
    capture.depthFresh = true;
    capture.reversedKnown = pass.reversedKnown;
    capture.reversed = pass.reversed;
    capture.depthKey = pass.depthKey;
    capture.depthDraws = pass.depthDraws;
    capture.velocity = pass.velocity;
    capture.velocityFormat = pass.velocityFormat;
    capture.velocityWidth = pass.velocityWidth;
    capture.velocityHeight = pass.velocityHeight;
    capture.velocityLeft = pass.left;
    capture.velocityTop = pass.top;
    capture.velocityFresh = true;
    capture.velocityKey = pass.velocityKey;
    capture.velocityDraws = pass.velocityDraws;
    capture.taaLeftOut = true;
    capture.gameJitterX = pass.jitterX;
    capture.gameJitterY = pass.jitterY;
    capture.gameJitterPeriod = pass.period;
    SceneColor picture{};
    picture.texture = pass.picture;
    picture.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    picture.width = pass.width;
    picture.height = pass.height;
    picture.left = pass.left;
    picture.top = pass.top;
    picture.format = pass.pictureFormat;
    Prepared prepared;
    PrepareLocked(feed, prepared, feed.frame + 1, nullptr, &picture, pass.output, &capture, pass.list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        pass.outputViewFormat);
    if (!prepared.composed) return refuse("not_composed");
    prepared.valid = true;
    prepared.taa12 = true;
    feed.prepared = prepared;
    feed.taaRefused = "";
    if (prepared.dlss.evaluated) {
        feed.taa12Run = feed.taa12Frame && feed.taa12Frame + 1 == feed.frame + 1 ? feed.taa12Run + 1 : 1;
        feed.taa12Frame = feed.frame + 1;
        feed.taa12Width = pass.width;
        feed.keptTaa.Taken();
        feed.unrealUpsample.Taken();
    }
    if (prepared.dlss.evaluated && feed.taaTaken++ == 0)
        Log(L"DLSS took the place of the game's anti-aliasing pass (DirectX 12): %ux%u -> its %ux%u output, on the game's list, with the "
            L"game's camera offset (%.3f, %.3f) as stored, period %u", pass.width, pass.height, pass.outputWidth, pass.outputHeight,
            double(pass.jitterX), double(pass.jitterY), pass.period);
    return prepared.dlss.evaluated ? live12::TaaAnswer::eDone : live12::TaaAnswer::eNotRun;
}

// The draw with which a scriptable Unity pipeline stretches its scaled camera image over the screen (live11's
// ScaleHandler), on the game's render thread: DLSS on that image, and its result for the draw to read.
bool OnScaleDraw11(const live11::ColourPass& pass, ID3D11ShaderResourceView** read) noexcept
{
    try {
        Feed& feed = gFeed;
        {
            std::lock_guard lock(feed.mutex);
            if (!feed.chain || !Observes11(feed) || feed.optiSuspended || !feed.switches.dlss
                || feed.scaleRecovery.blocked || pass.width != feed.scaleRecovery.width
                || pass.height != feed.scaleRecovery.height || feed.prepared.valid) return false;
            if (feed.optiD3D11)
                return OptiUpscales(feed) && !OptiGameUpscales(feed) && live_opti::ScaleEvent11(pass, &OnSceneColour, read);
            if (feed.seat != Seat::eDlssg) return false;
        }
        // urpdirect.1: the bridge takes its chain's lock and calls the feed inside it, as at a present, so the feed's lock
        // is not held here (the other order would deadlock against a present on another thread).
        return bridge::ScaleEvent(pass, read);
    } catch (...) { return false; }
}

// optigaps.1: Unreal's anti-aliasing pass on OptiScaler's DirectX 11 route (live11's handler there), on the game's render
// thread: the bridge's TAA event (alpha.29) through live_opti, which crosses the picture over and calls OnSceneColour.
bool OnTaaPass11(const live11::TaaPass& pass) noexcept
{
    // globalfix.1: each refusal says why on the observer's miss line (live11::NoteTaaMiss); before, the line pointed at the
    // bridge's lines, which this route never writes (Stray on OptiScaler, beta 1).
    const auto miss = [](const char* why) {
        live11::NoteTaaMiss(why);
        return false;
    };
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (!feed.chain) return miss("no_chain");
        if (!feed.optiD3D11) return miss("not_d3d11");
        if (feed.optiSuspended) return miss("optiscaler_suspended");
        if (live_opti::TaaEvent11(pass, &OnSceneColour)) return true;
        const char* const why = live_opti::SceneWhy();
        return miss(why && *why ? why : "optiscaler_refused");
    } catch (...) { return miss("exception"); }
}

live12::TaaAnswer OnTaaPass12(const live12::TaaPass& pass) noexcept
{
    try {
        const game_inputs::OwnWork own;   // V1.8: its DLSS is the feed's own
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        return TaaEventLocked(feed, pass);
    } catch (...) { return live12::TaaAnswer::eRefused; }
}

// ---------------------------------------------------------------- V1.8 game inputs: the game's own calls
// Which way up a call's textures are against the presented image ([SceneFeed] GameInputUpsideDown): Unity on Direct3D
// draws its render textures upside down and turns the picture over when it puts one on the screen.
bool GameUpsideDownLocked(const Feed& feed) noexcept
{
    switch (feed.switches.gameUpsideDown) {
    case live_policy::Flip::eOn: return true;
    case live_policy::Flip::eOff: return false;
    default: return unity_screen::Detect() != unity_screen::Runtime::eNone;
    }
}

// A DirectX 12 upscaler call of the game's (game_inputs::Call), on the game's thread with its list open: the frame's
// composition made from the call's own depth, vectors and picture, on that list, as at the anti-aliasing pass
// (d3d12taa.1), and DLSS written into the call's output in the upscaler's place where it can run. The present then
// takes the frame made here.
game_inputs::Answer GameCallLocked(Feed& feed, const game_inputs::Call& call) noexcept
{
    using game_inputs::Answer;
    const char* const runtime = game_inputs::RuntimeName(call.runtime);
    const auto refuse = [&](const char* why) {
        if (strcmp(why, feed.gameRefused)) {
            feed.gameRefused = why;
            Log(L"game inputs: a %hs call was not taken (%hs)", runtime, why);
        }
        return Answer::eNotTaken;
    };
    // dx12helper.1: a DirectX 11 game that upscales on a DirectX 12 device of its own, presented through the bridge. The
    // bridge's observer reads its scene in DirectX 11, so the call feeds nothing, but the picture is upscaled already: no
    // DLSS on the finished frame, and the resolution stays the game's (gameRecent).
    if (feed.chain && feed.bridged && !feed.optiSuspended) {
        feed.gameFrame = feed.frame + 1;
        feed.gameRuntime = uint32_t(call.runtime);
        return refuse("bridged_d3d11");
    }
    if (!feed.chain || feed.optiSuspended || feed.bridged || !feed.list) return refuse("no_chain");
    if (!call.list || !call.depth.resource || !call.motion.resource || !call.color.resource) return refuse("incomplete");
    ++feed.gameCallsFrame;
    // One a frame: a second call before the present (another view, a second pass) finds this one made. The first few
    // are described, so a game that upscales more than one view a frame shows which one feeds the generator.
    if (feed.prepared.valid && feed.prepared.number == feed.frame + 1) {
        if (feed.gameExtraLogged < 8) {
            ++feed.gameExtraLogged;
            Log(L"game inputs: another %hs call in the same frame (context %p, picture %ux%u, output %ux%u at %p); the first one "
                L"(context %p, output %p) feeds the generator, this one goes to the game's upscaler", runtime, call.context,
                call.color.width, call.color.height, call.output.width, call.output.height, static_cast<void*>(call.output.resource),
                feed.gameFirstContext, feed.gameFirstOutput);
        }
        return refuse("made_this_frame");
    }
    // The composer reads its textures from their origin.
    if (call.color.resource == call.depth.resource || call.color.resource == call.motion.resource
        || call.depth.resource == call.motion.resource) return refuse("overlapping_inputs");
    const D3D12_COMMAND_LIST_TYPE type = call.list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return refuse("list_type");
    RefreshSwitchesLocked(feed);
    const D3D12_RESOURCE_DESC depthDesc = call.depth.resource->GetDesc(), motionDesc = call.motion.resource->GetDesc();
    const D3D12_RESOURCE_DESC colorDesc = call.color.resource->GetDesc();
    if (!live_policy::ContainsRegion(depthDesc.Width, depthDesc.Height, call.depth.x, call.depth.y, call.depth.width, call.depth.height)
        || !live_policy::ContainsRegion(motionDesc.Width, motionDesc.Height, call.motion.x, call.motion.y, call.motion.width, call.motion.height)
        || !live_policy::ContainsRegion(colorDesc.Width, colorDesc.Height, call.color.x, call.color.y, call.color.width, call.color.height))
        return refuse("offset_part");
    SceneCapture capture{};
    capture.depth = call.depth.resource;
    capture.depthLeft = call.depth.x;
    capture.depthTop = call.depth.y;
    capture.velocityLeft = call.motion.x;
    capture.velocityTop = call.motion.y;

    capture.depthRead = DXGI_FORMAT(game_inputs::DepthRead(uint32_t(depthDesc.Format)));
    if (capture.depthRead == DXGI_FORMAT_UNKNOWN) return refuse("depth_format");
    capture.depthWidth = call.depth.width;
    capture.depthHeight = call.depth.height;
    capture.depthFresh = true;
    capture.reversedKnown = call.flagsKnown;
    capture.reversed = call.inverted;
    capture.depthKey = kGameKey | uint64_t(call.runtime);
    capture.velocity = call.motion.resource;
    capture.velocityFormat = DXGI_FORMAT(game_inputs::TypedColor(uint32_t(motionDesc.Format)));
    capture.velocityWidth = call.motion.width;
    capture.velocityHeight = call.motion.height;
    capture.velocityFresh = true;
    capture.velocityKey = kGameKey | (uint64_t(call.runtime) << 8);
    capture.gameInput = uint32_t(call.runtime);
    capture.gameScaleX = call.motionScaleX;
    capture.gameScaleY = call.motionScaleY;
    capture.jitterDeclared = true;
    capture.gameJitterX = call.jitterX;
    capture.gameJitterY = call.jitterY;
    capture.gameReset = call.reset;
    if (call.cameraKnown && feed.switches.gameCamera) {
        capture.gameCameraKnown = true;
        std::memcpy(capture.gameCamera, call.camera, sizeof(capture.gameCamera));
    }
    SceneColor picture{};
    picture.texture = call.color.resource;
    picture.state = D3D12_RESOURCE_STATES(call.color.state);
    picture.width = call.color.width;
    picture.height = call.color.height;
    picture.format = DXGI_FORMAT(game_inputs::TypedColor(uint32_t(colorDesc.Format)));
    picture.upsideDown = GameUpsideDownLocked(feed);
    picture.partial = colorDesc.Width != call.color.width || colorDesc.Height != call.color.height;
    picture.left = call.color.x;
    picture.top = call.color.y;
    // DLSS in the call's place: an upscaler of the game's (never its own DLSS), with GameDlss and Dlss on, on the DLSS-G
    // seat, into an output that is a whole texture of the call's output size (DLSS's image is copied into it).
    ID3D12Resource* target = nullptr;
    D3D12_RESOURCE_STATES targetState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    DXGI_FORMAT targetView = DXGI_FORMAT_UNKNOWN;
    if (game_inputs::Replaceable(call.runtime) && feed.switches.gameDlss && feed.seat == Seat::eDlssg && call.output.resource
        && !call.output.x && !call.output.y) {
        const D3D12_RESOURCE_DESC outputDesc = call.output.resource->GetDesc();
        if (outputDesc.Width == call.output.width && outputDesc.Height == call.output.height) {
            target = call.output.resource;
            targetState = D3D12_RESOURCE_STATES(call.output.state);
            targetView = DXGI_FORMAT(game_inputs::TypedColor(uint32_t(outputDesc.Format)));
        }
    }
    // The depth and vectors are read in compute: moved there for the call where they are not already.
    D3D12_RESOURCE_BARRIER before[2], after[2];
    UINT moved = 0;
    for (const game_inputs::Image12* image : {&call.depth, &call.motion}) {
        if (game_inputs::ComputeReadable(image->state)) continue;
        before[moved] = Transition(image->resource, D3D12_RESOURCE_STATES(image->state), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        after[moved] = Transition(image->resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATES(image->state));
        before[moved].Transition.Subresource = after[moved].Transition.Subresource = 0;
        ++moved;
    }
    if (moved) call.list->ResourceBarrier(moved, before);
    Prepared prepared;
    PrepareLocked(feed, prepared, feed.frame + 1, nullptr, &picture, target, &capture, call.list, targetState, targetView);
    if (moved) call.list->ResourceBarrier(moved, after);
    if (!prepared.composed) return refuse("not_composed");
    prepared.valid = true;
    prepared.game = true;
    feed.prepared = prepared;
    feed.gameFrame = feed.frame + 1;
    feed.gameRuntime = uint32_t(call.runtime);
    feed.gameRefused = "";
    feed.gameFirstContext = call.context;
    feed.gameFirstOutput = call.output.resource;
    if (feed.gameCalls++ == 0)
        Log(L"game inputs: the game's %hs call feeds the generator (depth %ux%u format %u reversed=%d/%d, vectors %ux%u format %u "
            L"scale %.4f/%.4f%hs, picture %ux%u format %u%hs, output %ux%u, DLSS in its place: %hs)", runtime, call.depth.width,
            call.depth.height, unsigned(depthDesc.Format), call.flagsKnown, call.inverted, call.motion.width, call.motion.height,
            unsigned(motionDesc.Format), double(call.motionScaleX), double(call.motionScaleY), call.displayMotion ? " display size" : "",
            call.color.width, call.color.height, unsigned(colorDesc.Format), picture.upsideDown ? " upside down" : "",
            call.output.width, call.output.height,
            target ? "asked" : !game_inputs::Replaceable(call.runtime) ? "never (the game's own DLSS)" : !feed.switches.gameDlss
                ? "switched off" : feed.seat != Seat::eDlssg ? "no DLSS-G seat" : "output not a whole texture");
    if (prepared.dlss.evaluated && feed.gameReplaced++ == 0)
        Log(L"DLSS took the place of the game's %hs upscaler: %ux%u -> %ux%u, on the game's list, with its jitter (%.3f, %.3f)", runtime,
            call.color.width, call.color.height, call.output.width, call.output.height, double(call.jitterX), double(call.jitterY));
    return prepared.dlss.evaluated ? Answer::eReplaced : Answer::eTaken;
}

game_inputs::Answer OnGameCall(const game_inputs::Call& call) noexcept
{
    // A call that arrives while this thread is already in one (anything the feed itself sets off) is never taken.
    static thread_local int depth = 0;
    if (depth > 0) return game_inputs::Answer::eNotTaken;
    struct Depth { Depth() noexcept { ++depth; } ~Depth() noexcept { --depth; } } inside;
    try {
        if (!Config().gameInputs || game_inputs::FrameGeneration(call.runtime)) return game_inputs::Answer::eNotTaken;
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        // MFG Unlock: ReShade may have wrapped the game's list; the feed records on the native one.
        ComPtr<ID3D12GraphicsCommandList> list;
        if (!call.list || !single_overlay::native::Unwrap(call.list, list) || !list) return game_inputs::Answer::eNotTaken;
        game_inputs::Call native = call;
        native.list = list.Get();
        return GameCallLocked(feed, native);
    } catch (...) { return game_inputs::Answer::eNotTaken; }
}

// MFG Unlock: FSR 2 built into the engine, read off its passes (live_d3d12.h, SetUpscalerHandler): the same call.
game_inputs::Answer OnBuiltUpscale12(const game_inputs::Call& call) noexcept
{
    const game_inputs::Answer answer = OnGameCall(call);
    if (answer != game_inputs::Answer::eNotTaken) {
        std::lock_guard lock(gFeed.mutex);
        gFeed.builtFrame = gFeed.frame + 1;
    }
    return answer;
}

// XeSS on DirectX 11 (game_inputs::Call11), on the game's render thread: the observer copies the call's depth and
// vectors as this frame's capture, and the bridge's anti-aliasing event (as Unreal's pass has it, alpha.29) composes
// the frame and writes DLSS's image into the call's output in XeSS's place.
// dlss11input.1: the game's own DLSS is only read. The present composes the frame from its depth and vectors, as on Vulkan.
// It upscales its picture whether they can be taken or not: no DLSS of the feed's on top, and the size stays the game's.
game_inputs::Answer OnGameCall11(const game_inputs::Call11& call) noexcept
{
    using game_inputs::Answer;
    try {
        if (!Config().gameInputs || !bridge::Active()) return Answer::eNotTaken;
        const bool dlss = call.runtime == game_inputs::Runtime::eDlss;
        const auto refuse = [&](const char* reason) {
            std::lock_guard lock(gFeed.mutex);
            if (dlss && strcmp(reason, gFeed.gameRefused)) {
                gFeed.gameRefused = reason;
                if (gFeed.gameDlss11Refusals++ < 8)
                    Log(L"game inputs: the game's dlss call on DirectX 11 was not taken (%hs; depth format %u, vectors format %u, "
                        L"%ux%u -> %ux%u); its own DLSS keeps running", reason, call.depthFormat, call.motionFormat, call.renderWidth,
                        call.renderHeight, call.outputWidth, call.outputHeight);
            }
            return Answer::eNotTaken;
        };
        if (dlss) {
            std::lock_guard lock(gFeed.mutex);
            if (gFeed.gameDlss11Frame == gFeed.frame + 1) return Answer::eNotTaken;   // one a frame, the first
            gFeed.gameFrame = gFeed.frame + 1;
            gFeed.gameRuntime = uint32_t(call.runtime);
        }
        if (!call.inputs) return refuse(call.why);
        live11::GameInput in;
        in.depth = call.depth;
        in.motion = call.motion;
        in.depthWidth = call.renderWidth;
        in.depthHeight = call.renderHeight;
        in.motionWidth = call.motionWidth;
        in.motionHeight = call.motionHeight;
        in.runtime = uint32_t(call.runtime);
        in.colourDepth = dlss;
        in.scaleX = call.motionScaleX;
        in.scaleY = call.motionScaleY;
        in.jitterX = call.jitterX;
        in.jitterY = call.jitterY;
        in.reset = call.reset;
        in.invertedKnown = call.flagsKnown;
        in.inverted = call.inverted;
        const char* why = "";
        if (!live11::OfferGameInput(in, &why)) return refuse(why);
        {
            std::lock_guard lock(gFeed.mutex);
            gFeed.gameFrame = gFeed.frame + 1;
            gFeed.gameRuntime = in.runtime;
            if (dlss) {
                gFeed.gameDlss11Frame = gFeed.frame + 1;
                gFeed.gameRefused = "";
            }
            if (gFeed.gameCalls++ == 0)
                Log(L"game inputs: the game's %hs call feeds the generator (depth %ux%u, vectors %ux%u scale %.4f/%.4f, output %ux%u)%hs",
                    game_inputs::RuntimeName(call.runtime), call.renderWidth, call.renderHeight, call.motionWidth, call.motionHeight,
                    double(call.motionScaleX), double(call.motionScaleY), call.outputWidth, call.outputHeight,
                    dlss ? "; its own DLSS keeps running" : "");
        }
        if (dlss) return Answer::eTaken;
        ComPtr<ID3D11Texture2D> picture, output;
        if (!call.color || !call.output || FAILED(call.color->QueryInterface(IID_PPV_ARGS(&picture)))
            || FAILED(call.output->QueryInterface(IID_PPV_ARGS(&output))))
            return Answer::eTaken;
        D3D11_TEXTURE2D_DESC pictureDesc{}, outputDesc{};
        picture->GetDesc(&pictureDesc);
        output->GetDesc(&outputDesc);
        live11::TaaPass pass;
        pass.picture = picture.Get();
        pass.width = call.renderWidth;
        pass.height = call.renderHeight;
        pass.format = pictureDesc.Format;
        pass.output = output.Get();
        pass.outputWidth = outputDesc.Width;
        pass.outputHeight = outputDesc.Height;
        pass.outputFormat = outputDesc.Format;
        tGameCall11 = true;
        const bool shown = bridge::GameUpscale(pass);
        tGameCall11 = false;
        if (shown) {
            std::lock_guard lock(gFeed.mutex);
            if (gFeed.gameReplaced++ == 0)
                Log(L"DLSS took the place of the game's XeSS (DirectX 11): %ux%u -> %ux%u", call.renderWidth, call.renderHeight,
                    outputDesc.Width, outputDesc.Height);
        }
        return shown ? Answer::eReplaced : Answer::eTaken;
    } catch (...) {
        tGameCall11 = false;
        return Answer::eNotTaken;
    }
}

// The tap asks before it takes a frame generation of the game's over (game_inputs::SetTakeoverQuery): the switch, the
// feed in this process, and the DLSS-G seat started on the game's device (the XeMFG switch keeps the game's own).
bool OnTakeoverQuery(ID3D12Device* device, const char*& why) noexcept
{
    try {
        game_inputs::TakeoverInputs in;
        in.switchOn = Config().gameFgTakeover && Config().gameInputs;
        in.feedWanted = Wanted() && Config().takeD3D12;
        in.d3d12 = device != nullptr;
        ComPtr<ID3D12Device> native;   // MFG Unlock: ReShade may have wrapped it
        in.dlssgSeat = in.switchOn && in.feedWanted && in.d3d12 && DlssgAsked() && single_overlay::native::Unwrap(device, native)
            && StartDlssg(native.Get(), false);
        why = game_inputs::TakeoverRefusal(in);
        return why == nullptr;
    } catch (...) {
        why = "exception";
        return false;
    }
}

// The tap's subscriptions, once, and a look at the modules loaded since the last one (device and chain creation).
void EnsureGameInputs() noexcept
{
    if (!Config().gameInputs) return;
    static std::once_flag once;
    std::call_once(once, [] {
        game_inputs::SetFeedHandler(&OnGameCall, &GameInputsWanted);
        game_inputs::SetFeedHandler11(&OnGameCall11);
        game_inputs::SetTakeoverQuery(&OnTakeoverQuery);
        Log(L"game inputs on: the game's FSR, XeSS and DLSS calls feed the generator%ls", Config().gameFgTakeover
            ? L"; its FSR and XeSS frame generation is taken over for DLSS-G" : L"");
    });
    game_inputs::Discover();
}
} // namespace

// ---------------------------------------------------------------- public
const live_policy::Settings& Config() noexcept
{
    static const live_policy::Settings settings = ReadSettings();
    return settings;
}

bool Wanted() noexcept { return TheGate().wanted; }
// MFG Unlock: DLSS Super Resolution of the game's own, beside it or loaded. feed_host.cpp says who serves such a game.
bool GameHasDlss() noexcept
{
    static const bool onDisk = [] {
        try { return !InputFileOnDisk(L"nvngx_dlss.dll").empty(); } catch (...) { return false; }
    }();
    if (onDisk) return true;
    const HMODULE module = GetModuleHandleW(L"nvngx_dlss.dll");
    return module && !seat_dlssg::OwnsRuntime(module, L"nvngx_dlss.dll");
}
bool GameInputsWanted() noexcept { return Config().gameInputs && Wanted(); }
namespace
{
// The DLSS-G seat may run in this process and counts on the model in NVIDIA's cache.
bool SeatModelFromCache() noexcept
{
    if (single_overlay::native::InsideLoader()) return false;
    try {
        return Wanted() && Config().generator != live_policy::Generator::eXemfg && !opti::Route() && !OptiUpscaleOnly()
            && seat_dlssg::ModelFromCache();
    } catch (...) { return false; }
}
}
void AnswerModelOverride() noexcept { seat_dlssg::AnswerModelOverride(&SeatModelFromCache); }
void BeforeNgxD3D11Init() noexcept { if (SeatModelFromCache()) seat_dlssg::PrepareModelOverride(); }
void OptiPluginReady() noexcept { gOptiReady.store(true, std::memory_order_release); }
bool OptiUpscaleOnly() noexcept
{
    return gOptiReady.load(std::memory_order_acquire) && !single_overlay::native::InsideLoader()
        && Config().optiUpscaleOnly && TheGate().independent;
}
const char* Refusal() noexcept { return TheGate().refusal; }

void OnDeviceD3D12(IUnknown* device) noexcept
{
    if (!device || single_overlay::native::InsideLoader() || !Wanted() || !Config().takeD3D12) return;
    try {
        // V1.8: the game's upscaler and frame generation modules hooked before it makes its swap chain and contexts.
        EnsureGameInputs();
        live12::OnDevice(device);
        // The private Streamline starts on the device that creates a queue, not on a probe the game throws away. With
        // the XeMFG switch on, that queue's device also decides whether XeFG can run behind it (OnFirstQueue).
        ComPtr<ID3D12Device> native;
        const char* available = "";
        const bool maybeBehind = !OptiUpscaleOnly() && Config().generator == live_policy::Generator::eAuto && XemfgOn();
        if ((DlssgAsked() || maybeBehind) && !seat_dlssg::Started() && !gDlssgStartTried.load() && seat_dlssg::Available(available)
            && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&native))) && native)
            seat_dlssg::WatchDevice(native.Get(), &OnFirstQueue);
    } catch (...) {}
}

// The feed's gate (Wanted) is not decided here: the device the watch sees decides it, as a gateway's would.
void OnAdapterEnumerated() noexcept
{
    if (single_overlay::native::InsideLoader() || !Config().enabled || !Config().takeD3D12) return;
    live12::WatchDeviceCreation();
}

live_policy::Seat SeatForD3D12(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc) noexcept
{
    if (tBridgeSeat != Seat::eNone) return tBridgeSeat;
    if (Config().discovery && Wanted()) discovery::OnChain("d3d12", window, desc);
    if (!queue || !Wanted() || !Config().takeD3D12 || opti::Route() || OptiUpscaleOnly()) return Seat::eNone;
    try {
        // V1.8: a chain the game's own frame generation runtime makes (FSR's or XeFG's, not taken over) is that
        // runtime's: a generator beneath it would generate a second time.
        if (Config().gameInputs && game_inputs::InsideFrameGeneration()) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true))
                Log(L"DirectX 12 swap chain made inside the game's own frame generation runtime: it stays the runtime's (no seat)");
            gNoSeatWhy = "game_frame_generation";
            return Seat::eNone;
        }
        EnsureGameInputs();
        if (!Config().force) {
            if (const wchar_t* module = InputModuleLoaded()) {
                static std::atomic<bool> logged{false};
                if (!logged.exchange(true)) Log(L"the game loaded %s: its own inputs feed frame generation, the feed stays out", module);
                return Seat::eNone;
            }
        }
        bool dlssg = false, behind = false;
        ComPtr<ID3D12CommandQueue> native;
        ComPtr<ID3D12Device> device;
        if (SUCCEEDED(queue->QueryInterface(IID_PPV_ARGS(&native))) && native
            && SUCCEEDED(native->GetDevice(IID_PPV_ARGS(&device))) && device) {
            const bool behindWanted = XemfgBehindDlssg(device.Get());
            if (DlssgAsked() || behindWanted) dlssg = StartDlssg(device.Get(), false);
#if MFG_UNLOCK_XESS
            // xemfgseat.1: XeFG's provider prepares on the game's device now, while the game still loads; a refusal
            // leaves XeMFG to the XeMFG host's own swap chain, as before.
            if (dlssg && behindWanted) behind = xess_d3d12::PrepareBehindStreamline(device.Get());
#endif
        }
        const live_policy::SeatChoice choice = Choose(dlssg, behind);
        Log(L"DirectX 12 swap chain: seat=%hs (%hs)", live_policy::SeatName(choice.seat), choice.why);
        // The DLSS-G start's own reason (a missing file, the step that failed) says more than "not ready".
        if (choice.seat != Seat::eNone) gNoSeatWhy = "";
        else if (const char* why = gNoSeatWhy.load(); !why || !*why) gNoSeatWhy = choice.why;
        return choice.seat;
    } catch (...) { return Seat::eNone; }
}

bool CreateD3D11(IDXGIFactory* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain** chain, HRESULT& hr) noexcept
{
    if (device && window && Config().discovery && Wanted()) discovery::OnChain("d3d11", window, desc);
    if (!device || !chain || !window || !Wanted() || !Config().bridgeD3D11 || bridge::Active() || opti::Route() || OptiUpscaleOnly()) return false;
    if (single_overlay::native::InsideLoader()) return false;
    // A DirectX 11 window of a DirectX 12 or Vulkan game (a launcher, a video player) is not the game.
    if (!gBridgedOnce.load() && !single_overlay::graphics_api::D3D11Game()) return false;
    if (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD) return false;
    if (single_overlay::graphics_api::D3D12Helper()) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            Log(L"DirectX 11 game with a DirectX 12 device of its own (an upscaler's): its swap chain is the game's (dx12helper.1)");
    }
    try {
        EnsureGameInputs();   // V1.8: XeSS on DirectX 11 among them
        ComPtr<ID3D11Device> device11;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device11))) || !device11) return false;
        ComPtr<IDXGIFactory2> factory2;
        {
            single_overlay::InternalScope internal;
            if (factory) factory->QueryInterface(IID_PPV_ARGS(&factory2));
            if (!factory2) {
                ComPtr<IDXGIDevice> dxgiDevice;
                ComPtr<IDXGIAdapter> adapter;
                if (SUCCEEDED(device11.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) && adapter)
                    adapter->GetParent(IID_PPV_ARGS(&factory2));
            }
        }
        if (!factory2) return false;
        const char* available = "";
        // Started already (a game that creates its swap chain again): the bridge's device is the same one.
        const bool dlssgFiles = DlssgAsked()
            && (seat_dlssg::Started() || (!gDlssgStartTried.load() && seat_dlssg::Available(available)));
        live_policy::SeatChoice choice = Choose(dlssgFiles);
        if (choice.seat == Seat::eNone) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true))
                Log(L"DirectX 11 swap chain stays DirectX 11: no generator (%hs; DLSS-G files: %hs)", choice.why,
                    dlssgFiles ? "found" : available);
            // dx12helper.1: a start already refused on the game's own DirectX 12 device (StartDlssg) named its step.
            const char* const before = gNoSeatWhy.load();
            if (!dlssgFiles && DlssgAsked() && available && *available) gNoSeatWhy = available;
            else if (!before || !*before) gNoSeatWhy = choice.why;
            return false;
        }
        // DLSS can run behind this chain: the presentation chain then has the window's size, so a game set to a
        // smaller size is upscaled to it (and stretched over it while DLSS waits for its inputs).
        const char* dlssWhy = "";
        const bool upscale = Config().dlss && seat_dlssg::DlssAvailable(dlssWhy);
        bridge::Request request;
        request.factory = factory2.Get();
        request.device = device11.Get();
        request.window = window;
        request.desc = desc;
        request.fullscreenGiven = fullscreen != nullptr;
        if (fullscreen) request.fullscreen = *fullscreen;
        ComPtr<IDXGISwapChain1> created;
        for (int attempt = 0; attempt < 2 && !created; ++attempt) {
            request.seat = choice.seat;
            request.outputAtWindow = upscale && choice.seat == Seat::eDlssg;
            // An FP16 game in HDR is presented as HDR10 for DLSS-G, which generates nothing on FP16 ([SceneFeed] Hdr10).
            request.hdr10 = Config().hdr10 && choice.seat == Seat::eDlssg;
            const char* why = "";
            if (choice.seat == Seat::eDlssg) gDlssgStartTried = true;   // the bridge starts it on its own device
            tBridgeSeat = choice.seat;
            const bool made = bridge::Create(request, &created, why);
            tBridgeSeat = Seat::eNone;
            Log(L"DirectX 11 bridge %s: seat=%hs (%hs) %ux%u format=%u samples=%u effect=%u output=%hs (dlss: %hs)%s%hs",
                made ? L"created" : L"refused", live_policy::SeatName(choice.seat), choice.why, desc.Width, desc.Height,
                unsigned(desc.Format), desc.SampleDesc.Count, unsigned(desc.SwapEffect),
                request.outputAtWindow ? "window" : "game", upscale ? "available" : !Config().dlss ? "switched_off" : dlssWhy,
                made ? L"" : L" step=", made ? "" : why);
            gNoSeatWhy = made && created ? "" : why;
            if (made && created) break;
            created.Reset();
            // DLSS-G could not start: XeMFG takes the chain when the player switched it on.
            if (choice.seat != Seat::eDlssg) break;
            choice = Choose(false);
            if (choice.seat == Seat::eNone) break;
        }
        if (!created) return false;
        gBridgedOnce = true;
        *chain = created.Detach();
        hr = S_OK;
        return true;
    } catch (...) { tBridgeSeat = Seat::eNone; return false; }
}

live_policy::Seat PendingSeat() noexcept { return tBridgeSeat; }

// ---- Vulkan games (V1.8.1, vulkan_front.h)
namespace
{
bool DlssgFiles(const char*& why) noexcept
{
    return DlssgAsked() && (seat_dlssg::Started() || (!gDlssgStartTried.load() && seat_dlssg::Available(why)));
}
// NVIDIA's driver is installed: its NVAPI is in System32 with every one.
bool NvidiaDriver() noexcept
{
    wchar_t path[MAX_PATH + 16]{};
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (!length || length >= MAX_PATH || wcscat_s(path, L"\\nvapi64.dll")) return true;
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}
bool DecideVulkan() noexcept
{
    try {
        const char* why = "";
        const char* files = "";
        if (!Config().bridgeVulkan) why = "switched_off";
        else if (!Wanted()) why = Refusal();
        else if (optiscaler_host::Detected()) why = "optiscaler";
        // Windows' DirectX 12 loads dxgi.dll by name and would get DXVK's: DirectX 10 and 11 on DXVK stay as they are.
        // DirectX 8 and 9 on DXVK bring no dxgi.dll.
        else if (dxvk_module::Is(GetModuleHandleW(L"dxgi.dll"), L"dxgi.dll")) why = "dxvk_dxgi";
        // XeMFG in a Vulkan game with DLSS upscaling has the game's own depth and vectors (xess/vulkan/vk_host.h). Only where
        // DLSS can run: on another maker's card a game that ships it uses XeSS or FSR, which are read here.
        // MFG Unlock: with either backend; its own Vulkan routes read the game's DLSS calls (xemfg/native_vulkan.cpp).
        else if (NvidiaDriver() && GameHasDlss()) why = "game_inputs_on_disk";
        else if (Choose(DlssgFiles(files)).seat == Seat::eNone) why = *files ? files : "no_generator";
        Log(L"Vulkan chains %ls the DirectX 12 presentation chain: %hs", *why ? L"do not get" : L"get", *why ? why : "available");
        if (*why) gNoSeatWhy = why;
        return !*why;
    } catch (...) { return false; }
}
}

bool VulkanPrepared() noexcept
{
    // Asked at the instance's creation first: what the device is given then has to match what its chains get later.
    if (single_overlay::native::InsideLoader()) return false;
    static const bool prepared = DecideVulkan();
    return prepared;
}

live_policy::Seat RemoteSeat(const char*& why) noexcept
{
    try {
        why = "not_prepared";
        if (!VulkanPrepared()) {
            if (const char* const said = gNoSeatWhy.load(); said && *said) why = said;
            return Seat::eNone;
        }
        if (opti::Route() || OptiUpscaleOnly()) return Seat::eNone;
        const char* files = "";
        const live_policy::SeatChoice choice = Choose(DlssgFiles(files));
        if (choice.seat == Seat::eNone) gNoSeatWhy = why = *files ? files : choice.why;
        if (choice.seat == Seat::eDlssg) gDlssgStartTried = true;
        return choice.seat;
    } catch (...) { return Seat::eNone; }
}
void RemoteCreating(live_policy::Seat seat) noexcept { tBridgeSeat = seat; }

bool CreateVulkan(const vulkan_front::Request& asked, VkSwapchainKHR* chain) noexcept
{
    if (!asked.info || !chain || !asked.window || single_overlay::native::InsideLoader()) return false;
    try {
        const VkSwapchainCreateInfoKHR& info = *asked.info;
        if (Config().discovery && Wanted()) {
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = info.imageExtent.width;
            desc.Height = info.imageExtent.height;
            desc.BufferCount = info.minImageCount;
            desc.SampleDesc.Count = 1;
            discovery::OnChain("vulkan", asked.window, desc);
        }
        if (!VulkanPrepared() || opti::Route() || OptiUpscaleOnly()) return false;
        // As in SeatForD3D12: a chain the game's own frame generation makes stays that runtime's.
        if (Config().gameInputs && game_inputs::InsideFrameGeneration()) {
            gNoSeatWhy = "game_frame_generation";
            static std::atomic<bool> told{false};
            if (!told.exchange(true)) Log(L"Vulkan chain made inside the game's own frame generation: it stays that runtime's");
            return false;
        }
        if (GetWindowLongPtrW(asked.window, GWL_STYLE) & WS_CHILD) return false;
        // The game asks its XeSS what the device needs before it makes one, so the module is there by now.
        if (Config().gameInputs) game_inputs::SetFeedHandlerVk(&vulkan_inputs::OnCall);
        EnsureGameInputs();
        const char* files = "";
        live_policy::SeatChoice choice = Choose(DlssgFiles(files));
        if (choice.seat == Seat::eNone) {
            gNoSeatWhy = *files ? files : choice.why;
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true))
                Log(L"Vulkan chain left to the game: %hs (%hs) start_tried=%d", choice.why, *files ? files : "-", gDlssgStartTried.load());
        }
        vulkan_front::Request request = asked;
        for (int attempt = 0; attempt < 2 && choice.seat != Seat::eNone; ++attempt) {
            request.seat = choice.seat;
            request.hdr10 = Config().hdr10 && choice.seat == Seat::eDlssg;   // as CreateD3D11
            const char* why = "";
            if (choice.seat == Seat::eDlssg) gDlssgStartTried = true;
            tBridgeSeat = choice.seat;
            const bool made = vulkan_front::Create(request, chain, why);
            tBridgeSeat = Seat::eNone;
            gNoSeatWhy = made ? "" : why;
            if (made) return true;
            Log(L"Vulkan bridge refused: seat=%hs (%hs) %ux%u format=%d step=%hs", live_policy::SeatName(choice.seat), choice.why,
                info.imageExtent.width, info.imageExtent.height, int(info.imageFormat), why);
            // DLSS-G could not start: XeMFG takes the chain when the player switched it on.
            if (choice.seat != Seat::eDlssg || seat_dlssg::Started()) break;
            choice = Choose(false);
        }
        return false;
    } catch (...) { tBridgeSeat = Seat::eNone; return false; }
}

bool WouldBridgeD3D11() noexcept
{
    if (!Wanted() || !Config().bridgeD3D11 || bridge::Active() || opti::Route() || OptiUpscaleOnly()) return false;
    try {
        if (!gBridgedOnce.load() && !single_overlay::graphics_api::D3D11Game()) return false;
        const char* available = "";
        const bool dlssgFiles = DlssgAsked()
            && (seat_dlssg::Started() || (!gDlssgStartTried.load() && seat_dlssg::Available(available)));
        return Choose(dlssgFiles).seat != Seat::eNone;
    } catch (...) { return false; }
}

constexpr uint32_t kUpscalerLookPresents = 300, kUpscalerLooks = 60;
void BeforePresent(IDXGISwapChain* chain, IUnknown* queue, live_policy::Seat seat) noexcept
{
    if (!chain || !Wanted() || opti::Route()) return;
    const cost::Timer timer(cost::kPresent);
    try {
        // V1.8.1: a Vulkan game may load its upscaler's DLL long after its chain, when the player picks it. Looked for
        // every few seconds while no call was read, and not for ever. (DirectX games are looked at with every chain.)
        if (vulkan_front::Active() && Config().gameInputs) {
            static std::atomic<uint32_t> presents{0};
            const uint32_t now = presents.fetch_add(1, std::memory_order_relaxed);
            if (now % kUpscalerLookPresents == kUpscalerLookPresents - 1 && now < kUpscalerLooks * kUpscalerLookPresents
                && !gFeed.gameRuntime)
                game_inputs::Discover();
        }
        // V1.8: what the feed evaluates here (its DLSS through the seat's Streamline) is not a call of the game's.
        const game_inputs::OwnWork own;
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (seat == Seat::eNone) {
            if (feed.chain == chain) DetachLocked(feed, "no_generator");
            return;
        }
        if (feed.chain != chain || feed.seat != seat) {
            if (feed.refusedChain == chain && feed.refusedSeat == seat) return;
            if (feed.chain && feed.chain != chain) return;   // one chain per process: the first keeps the feed
            if (feed.chain) DetachLocked(feed, "seat_changed");
            if (!AttachLocked(feed, chain, queue, seat)) return;
        }
        gPresentThread = GetCurrentThreadId();
        if (feed.ngx && feed.optiSuspended) return;
        feed.ngxCopyBack = false;
        RunFrameLocked(feed);
        if (feed.ngx && feed.optiD3D11 && !live_opti::FinishPresent11(feed.ngxCopyBack)) {
            feed.optiSuspended = true;
            BreakHistoryLocked(feed);
            Log(L"OptiScaler NGX shared fence or back buffer unavailable, suspended until chain recreation");
        }
        if (feed.yielded >= kYieldFrames) {
            Log(L"another source feeds the generator (the game's own inputs): the feed stands down for this chain");
            DetachLocked(feed, "yielded");
            feed.refusedChain = chain;
            feed.refusedSeat = seat;
        }
    } catch (...) {}
}

void PresentImage(IDXGISwapChain* chain, const SceneColor* image) noexcept
{
    // optigaps.1: on OptiScaler's route too, for its DirectX 12 chain under the menu's proxy (ScaledChain).
    if (!chain) return;
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        feed.presentImage = image ? *image : SceneColor{};
        feed.presentImageChain = image ? chain : nullptr;
    } catch (...) {}
}

void ScaledChain(IDXGISwapChain* chain, bool capable) noexcept
{
    if (!chain) return;
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (capable) feed.scaledChain = chain;
        else if (feed.scaledChain == chain) feed.scaledChain = nullptr;
    } catch (...) {}
}

void PartialPresent(IDXGISwapChain* chain) noexcept
{
    if (!chain) return;
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (!feed.chain || (feed.chain != chain && !(feed.opti && SameChain(feed.chain, chain)))) return;
        feed.presentImage = {};
        feed.presentImageChain = nullptr;
        BreakHistoryLocked(feed);
        if (feed.seat == Seat::eDlssg) seat_dlssg::BeforePresent(nullptr, nullptr);
    } catch (...) {}
}

// gameprofile.7: a game whose physics follow its frame rate waits here for its next frame, before Reflex's own sleep and the
// frame's start, so nothing of the wait counts as latency. On the thread that presents, with no lock of the feed's held.
static void HoldGameSpeed(IDXGISwapChain* chain)
{
    uint32_t fps = 0;
    {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (opti::Route() || feed.chain != chain) return;
        if (feed.bridged && !feed.vulkan && feed.switches.gameSpeed && !*creation_screen::SpeedMod()) fps = creation_screen::SpeedFps();
        if (fps != feed.speedFps) {
            feed.speedFps = fps;
            if (fps) Log(L"the game's physics follow its frame rate: its own frames are held at %u a second, generated ones come on top "
                         L"([SceneFeed] GameSpeed=0 lets them go)", fps);
            else Log(L"the game's own frames are no longer held (switch=%d, another mod sees to its speed: %hs)", feed.switches.gameSpeed,
                *creation_screen::SpeedMod() ? creation_screen::SpeedMod() : "no");
        }
    }
    static game_clock::Pace pace;
    static const HANDLE timer = [] {
        const HANDLE fine = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        return fine ? fine : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }();
    LARGE_INTEGER rate{}, now{};
    QueryPerformanceFrequency(&rate);
    QueryPerformanceCounter(&now);
    const int64_t due = pace.Due(now.QuadPart, fps ? (rate.QuadPart + fps - 1) / fps : 0);
    for (int64_t left = due - now.QuadPart; left > 0; left = due - now.QuadPart) {
        // The timer can wake half a millisecond late: the last of the wait is spun.
        LARGE_INTEGER wait{};
        wait.QuadPart = -((left - rate.QuadPart / 1400) * 10000000 / rate.QuadPart);
        if (timer && wait.QuadPart < 0 && SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
        else for (int spin = 0; spin < 16; ++spin) YieldProcessor();
        QueryPerformanceCounter(&now);
    }
}

void AfterPresent(IDXGISwapChain* chain, HRESULT result) noexcept
{
    if (!chain) return;
    try {
        HoldGameSpeed(chain);
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (feed.presentImageChain == chain) {
            feed.presentImage = SceneColor{};
            feed.presentImageChain = nullptr;
        }
        if (opti::Route() || feed.chain != chain) return;
        if (feed.seat == Seat::eDlssg) seat_dlssg::AfterPresent(result);
        if (feed.optiD3D11) live_opti::EndFrame11();
        else if (!feed.bridged) live12::EndFrame();
        if (FAILED(result) || result == DXGI_STATUS_OCCLUDED) BreakHistoryLocked(feed);
        // The next frame's sub-pixel offset: the frame just presented is complete, the next has not begun here.
        if (feed.jitterDue) {
            SetObserverJitter(feed, feed.jitterNext.x, feed.jitterNext.y);
            feed.jitterOn = feed.jitterNextOn;
            feed.jitterDue = false;
        }
    } catch (...) {}
}

bool Resizing(IDXGISwapChain* chain) noexcept
{
    if (!chain) return true;
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (!feed.chain || (feed.chain != chain && !(feed.opti && SameChain(feed.chain, chain)))) return true;
        if (feed.seat == Seat::eDlssg) seat_dlssg::Resizing();
        feed.presentImage = SceneColor{};
        feed.presentImageChain = nullptr;
        BreakHistoryLocked(feed);
        if (!DrainLocked(feed)) {
            Log(L"resize deferred while SceneFeed's GPU work is outstanding");
            return false;
        }
        return true;
    } catch (...) { return false; }
}

void Resized(IDXGISwapChain* chain, HRESULT result) noexcept
{
    if (!chain || opti::Route()) return;
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (feed.chain != chain) return;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        if (SUCCEEDED(result) && feed.chain3 && SUCCEEDED(feed.chain3->GetDesc1(&desc)) && desc.Width && desc.Height) {
            feed.width = desc.Width;
            feed.height = desc.Height;
            if (feed.optiD3D11) live_opti::Resized11(desc.Width, desc.Height);
            else if (!feed.bridged) live12::Resized(desc.Width, desc.Height);
            Log(L"chain resized to %ux%u", desc.Width, desc.Height);
        }
        if (feed.seat == Seat::eDlssg) seat_dlssg::Resized(feed.width, feed.height);
    } catch (...) {}
}

void ColorSpace(IDXGISwapChain* chain, DXGI_COLOR_SPACE_TYPE space) noexcept
{
    if (!chain) return;
    try {
        std::lock_guard lock(gSpaceMutex);
        gSpaceChain = chain;
        gSpace = space;
    } catch (...) {}
}

void Detach(IDXGISwapChain* chain) noexcept
{
    // OptiScaler's route: its chain goes when OptiScaler says (opti::Detach).
    if (!chain || opti::Route()) return;
    try {
        {
            std::lock_guard lock(gSpaceMutex);
            if (gSpaceChain == chain) gSpaceChain = nullptr;
        }
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (feed.refusedChain == chain) feed.refusedChain = nullptr;
        if (feed.chain == chain) DetachLocked(feed, "chain_released");
    } catch (...) {}
}

bool Serves(IDXGISwapChain* chain) noexcept
{
    try {
        std::lock_guard lock(gFeed.mutex);
        return chain && gFeed.chain == chain;
    } catch (...) { return false; }
}

void FirstSubmit() noexcept
{
    // The seat's markers belong to the presenting thread; a frame submitted from another thread gets them at Present.
    if (gSeat.load(std::memory_order_relaxed) == Seat::eDlssg && GetCurrentThreadId() == gPresentThread.load(std::memory_order_relaxed))
        seat_dlssg::FirstSubmit();
}

Status Snapshot() noexcept
{
    Status status;
    try {
        std::lock_guard lock(gFeed.statusMutex);
        status = gFeed.status;
    } catch (...) {}
    const Gate& gate = TheGate();
    status.wanted = gate.wanted;
    status.refusal = gate.refusal;
    // A game with Streamline of its own has loaded it by the time a menu draws; one that has not may hold a leftover.
    status.refusalFile = GetModuleHandleW(L"sl.interposer.dll") ? "" : gate.file.c_str();
    if (status.seat == Seat::eNone) status.seatWhy = gNoSeatWhy.load();
    if (!status.seatWhy) status.seatWhy = "";
    status.dlssgFilesWhy = "";
    status.dlssgStartWhy = "";
    if (status.wanted && !gate.independent && !seat_dlssg::Started()) {
        const char* why = "";
        if (!seat_dlssg::Available(why) && why) status.dlssgFilesWhy = why;
        status.dlssgStartWhy = seat_dlssg::Snapshot().why;
    }
    if (!status.dlssWhy) status.dlssWhy = "";
    return status;
}

// ---------------------------------------------------------------- OptiScaler's FG input (live_opti.h)
namespace opti
{
bool Route() noexcept { const Gate& gate = TheGate(); return gate.wanted && gate.opti; }

uint32_t Options() noexcept
{
    try {
        const auto& settings = Config();
        uint32_t options = 0;
        // [SceneFeed] Hdr10=0: FP16 presented as FP16 (no frame generation), as behind the bridge.
        if (!settings.hdr10) options |= OptiFgOption_KeepFp16;
        // The bridge's outputAtWindow: the window's size is presented, DLSS upscales the game's smaller frame to it.
        if (settings.scaleOutput && settings.dlss) options |= OptiFgOption_OutputAtWindow;
        return options;
    } catch (...) { return 0; }
}

bool Available(bool d3d11, char* why, size_t whySize) noexcept
{
    const char* reason = "";
    try {
        if (!Wanted()) reason = Refusal();
        else if (!Route()) reason = "not_optiscaler_route";
        else if (d3d11 && !Config().bridgeD3D11) reason = "d3d11_switched_off";
        else if (!d3d11 && !Config().takeD3D12) reason = "d3d12_switched_off";
        else if (std::wstring antiCheat; census::AntiCheatRunning(antiCheat)) reason = "anti_cheat";
    } catch (...) { reason = "exception"; }
    if (why && whySize) snprintf(why, whySize, "MFG Unlocker SceneFeed is off: %s", *reason ? reason : "-");
    Log(L"OptiScaler asks for its FG input on a DirectX %u game: %hs", d3d11 ? 11u : 12u, *reason ? reason : "available");
    return !*reason;
}

bool Attach(const OptiFgAttach& attach) noexcept
{
    if (!Route() || !attach.swapChain || !attach.d3d12Queue) return false;
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (feed.chain) DetachLocked(feed, "optiscaler_attach_again");
        feed.refusedChain = nullptr;
        const bool attached = AttachLocked(feed, static_cast<IDXGISwapChain*>(attach.swapChain),
            static_cast<IUnknown*>(attach.d3d12Queue), Seat::eOptiScaler, &attach);
        Log(L"OptiScaler's FG input %hs: DirectX %u, %ux%u, FG output %u", attached ? "attached" : "refused",
            attach.api == uint32_t(OptiFgApi_Dx11) ? 11u : 12u, attach.width, attach.height, attach.output);
        return attached;
    } catch (...) { return false; }
}

void FrameEnd() noexcept
{
    const cost::Timer timer(cost::kPresent);
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        // optigaps.1: the FG chain's size from its last present, for the game's frame when OptiScaler keeps it larger.
        if (feed.chain && feed.optiD3D11 && !feed.ngx) live_opti::FrameEnd11(feed.width, feed.height);
    } catch (...) {}
}

bool Frame(const OptiFgPresent& present, OptiFgFrame& frame) noexcept
{
    const cost::Timer timer(cost::kPresent);
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (!feed.chain || !feed.opti || feed.ngx) return false;
        gPresentThread = GetCurrentThreadId();
        if (feed.resizeFence) {
            // Poll the original point. Do not extend the wait by another second every Present.
            if (feed.resizeFence == UINT64_MAX) feed.resizeFence = MarkQueueLocked(feed);
            if (!d3d12_fence::Reached(feed.fence->GetCompletedValue(), feed.resizeFence))
                return live_opti::HoldFrame(frame);
            feed.resizeFence = 0;
        }
        live_opti::PresentCheck check;
        const char* refused = !SignalPendingLocked(feed) ? "previous_queue_signal" : live_opti::CheckPresent(present, feed.optiDevice,
            feed.queue.Get(), feed.fence.Get(), feed.fenceValue, check);
        if (!refused && check.viaBase && !feed.optiBaseLogged) {
            Log(L"OptiScaler present device matched by public base, present=%llu", static_cast<unsigned long long>(present.presentId));
            feed.optiBaseLogged = true;
        }
        if (!refused && check.changed) {
            auto* const queue = static_cast<ID3D12CommandQueue*>(present.d3d12Queue);
            if (feed.optiD3D11 ? live_opti::UseQueue11(queue) : live12::UseQueue(queue)) {
                feed.queue = queue;
                Log(L"OptiScaler changed the FG queue. Work ordered after the previous queue, restarting history");
            } else refused = "observer_queue";
        }
        if (refused || check.changed) {
            // Never export a scene event prepared on the old queue. The next valid present can warm up again.
            if (refused && (!feed.optiHold || strcmp(feed.optiHold, refused)))
                Log(L"OptiScaler frame held (%hs) present=%llu ownerHr=0x%08X base=%d size=%ux%u node=0x%X", refused,
                    static_cast<unsigned long long>(present.presentId), unsigned(check.ownerResult), int(check.viaBase),
                    feed.width, feed.height, feed.queue->GetDesc().NodeMask);
            feed.optiHold = refused;
            ++feed.frame;
            BreakHistoryLocked(feed);
            feed.optiSuspended = refused != nullptr;
            return live_opti::HoldFrame(frame);
        }
        if (feed.optiSuspended) Log(L"OptiScaler queue and buffer accepted again");
        feed.optiHold = nullptr;
        feed.optiSuspended = false;
        // The image the audit would read has OptiScaler's menu over it while that is open: the comparison starts again
        // once it closes.
        const bool menuOpen = (present.flags & OptiFgPresent_MenuOpen) != 0;
        if (menuOpen != feed.optiMenuOpen) compose::ResetHistory();
        feed.optiMenuOpen = menuOpen;
        // optigaps.1: the game's own upscaler runs through OptiScaler (this present is the next frame), and the FG output
        // is none.
        if ((feed.optiFeatures & OptiFgFeature_GameUpscales) && (present.flags & OptiFgPresent_GameUpscales)) {
            feed.optiGameUpscaleFrame = feed.frame + 1;
            if (!feed.optiGameUpscalesLogged) {
                feed.optiGameUpscalesLogged = true;
                Log(L"OptiScaler says the game's own upscaler runs through it: the feed's DLSS and its resolution asks stand down; "
                    L"its depth and vectors still go to OptiScaler's frame generation");
            }
        }
        const bool withoutFg = (feed.optiFeatures & OptiFgFeature_WithoutFg) && (present.flags & OptiFgPresent_WithoutFg);
        if (withoutFg != feed.optiWithoutFg)
            Log(L"OptiScaler's FG output is %ls", withoutFg ? L"none: its swap chain presents the feed's frames without generating"
                                                             : L"set again");
        feed.optiWithoutFg = withoutFg;
        OptiIo io;
        io.backBuffer = static_cast<ID3D12Resource*>(present.backBuffer);
        io.out = &frame;
        RunFrameLocked(feed, &io);
        if (io.given) return true;
        feed.optiGenerate = live_policy::OptiGenerate{};
        return live_opti::HoldFrame(frame);
    } catch (...) { return live_opti::HoldFrame(frame); }
}

void Presented(const OptiFgPresent* present, int32_t result) noexcept
{
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (!feed.chain || !feed.opti || feed.ngx) return;
        if (feed.optiD3D11) live_opti::EndFrame11();
        else live12::EndFrame();
        if (FAILED(result) || result == DXGI_STATUS_OCCLUDED) BreakHistoryLocked(feed);
        // optiupscale.1: the next frame's sub-pixel offset, as AfterPresent sets it on the feed's own chains (only behind
        // an upscale that ran, PlanJitterLocked).
        if (feed.jitterDue) {
            SetObserverJitter(feed, feed.jitterNext.x, feed.jitterNext.y);
            feed.jitterOn = feed.jitterNextOn;
            feed.jitterDue = false;
        }
    } catch (...) {}
}

void Resize(bool done, int32_t) noexcept
{
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (!feed.chain || !feed.opti || feed.ngx) return;
        if (done) return;   // the next present brings the new size (RunFrameLocked follows it)
        // OptiScaler's notification cannot veto a resize. Withhold the next frame if this
        // queue still has outstanding readers, including a generator after the last list.
        const uint64_t value = MarkQueueLocked(feed);
        if (!d3d12_fence::Wait(feed.fence.Get(), value, feed.fenceEvent, kDrainMs)) {
            feed.resizeFence = value;
            feed.optiSuspended = true;
            Log(L"OptiScaler resizing with SceneFeed GPU work outstanding, suspending the feed");
        }
        BreakHistoryLocked(feed);
    } catch (...) {}
}

void Detach(uint32_t reason) noexcept
{
    try {
        Feed& feed = gFeed;
        std::lock_guard lock(feed.mutex);
        if (!feed.chain || !feed.opti || feed.ngx) return;
        Log(L"OptiScaler lets go of its FG swap chain (reason %u)", reason);
        DetachLocked(feed, "optiscaler_detach");
    } catch (...) {}
}
}
}
