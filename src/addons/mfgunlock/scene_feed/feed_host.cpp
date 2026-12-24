// SPDX-License-Identifier: MIT
#include "feed_host.hpp"

#include "game_inputs/game_inputs.h"
#include "overlay_graphics_api.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "scene_feed/live.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/seat_dlssg.h"

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>

namespace mfgunlock::scenefeed {
namespace {
using Microsoft::WRL::ComPtr;
namespace live = ::scene_feed::live;
namespace policy = ::scene_feed::live_policy;
namespace inputs = ::game_inputs;

Callbacks g_callbacks;
std::atomic<uint32_t> g_presented{0};
std::atomic_bool g_xemfg_chain{false};
std::atomic_bool g_subscribed{false};  // a game with DLSS: its FSR and XeSS calls go to sl_host or the XeMFG adapter

bool AskedFor() noexcept { return g_callbacks.wanted != nullptr && g_callbacks.wanted(); }
std::atomic_bool g_dlss_in_12{false};    // a game with DLSS made its DirectX 12 device: the other routes have it
bool Xemfg() noexcept { return g_callbacks.xemfg != nullptr && g_callbacks.xemfg(); }
bool InsideLoader() noexcept { return single_overlay::native::InsideLoader(); }

const char* RuntimeTitle(inputs::Runtime runtime) noexcept {
  switch (runtime) {
    case inputs::Runtime::eFsr: return "FSR";
    case inputs::Runtime::eFsr2: return "FSR 2";
    case inputs::Runtime::eFsr3: return "FSR 3";
    case inputs::Runtime::eXess:
    case inputs::Runtime::eXess11: return "XeSS";
    case inputs::Runtime::eDlss: return "DLSS";
    case inputs::Runtime::eFsrFg: return "FSR Frame Generation";
    case inputs::Runtime::eXefg: return "XeSS Frame Generation";
    default: return "";
  }
}

// A FSR or XeSS upscaler call of a game with DLSS. DLSS's own calls are read by the NGX hooks already.
inputs::Answer OnDlssGameCall(const inputs::Call& call) noexcept {
  if (g_callbacks.upscaler_call == nullptr || call.list == nullptr || call.runtime == inputs::Runtime::eDlss ||
      inputs::FrameGeneration(call.runtime) || call.depth.resource == nullptr || call.motion.resource == nullptr)
    return inputs::Answer::eNotTaken;
  UpscalerCall out;
  out.runtime = RuntimeTitle(call.runtime);
  out.list = call.list;
  XemfgFrame& frame = out.frame;
  frame.depth = call.depth.resource;
  frame.depth_state = call.depth.state;
  frame.depth_x = call.depth.x;
  frame.depth_y = call.depth.y;
  frame.width = call.depth.width;
  frame.height = call.depth.height;
  frame.motion = call.motion.resource;
  frame.motion_state = call.motion.state;
  frame.motion_x = call.motion.x;
  frame.motion_y = call.motion.y;
  frame.motion_width = call.motion.width;
  frame.motion_height = call.motion.height;
  frame.scale_x = call.motionScaleX;
  frame.scale_y = call.motionScaleY;
  frame.jitter_x = call.jitterX;
  frame.jitter_y = call.jitterY;
  frame.vertical_fov = call.cameraFovY;
  frame.reversed = call.flagsKnown && call.inverted;
  frame.jittered_motion = call.jitteredMotion;
  frame.reset = call.reset;
  out.output = call.output.resource;
  out.output_state = call.output.state;
  g_callbacks.upscaler_call(out);
  return inputs::Answer::eNotTaken;  // the game's upscaler runs as it is
}
bool SubscriberWants() noexcept { return AskedFor(); }

// The game's FSR and XeSS modules often load when the player picks them in the menu, long after the swap chain.
DWORD WINAPI Watcher(void*) {
  for (;;) {
    inputs::Discover();
    if (g_callbacks.discover_ngx != nullptr) g_callbacks.discover_ngx();
    Sleep(2000);
  }
}
void StartWatcher() noexcept {
  static std::atomic_bool started{false};
  if (started.exchange(true)) return;
  HMODULE self = nullptr;  // the thread and the hooks it places stay for the process
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                     reinterpret_cast<LPCWSTR>(&StartWatcher), &self);
  if (HANDLE thread = CreateThread(nullptr, 0, &Watcher, nullptr, 0, nullptr)) CloseHandle(thread);
}
// The feed is off because the game has DLSS: only its FSR and XeSS calls are read, for the part of the addon that
// serves such a game.
void SubscribeForDlssGame() noexcept {
  if (!live::GameHasDlss() || !live::Config().gameInputs) return;
  if (!g_subscribed.exchange(true)) inputs::SetFeedHandler(&OnDlssGameCall, &SubscriberWants);
  inputs::Discover();
  StartWatcher();
}
}  // namespace

void Initialize(const Callbacks& callbacks) noexcept {
  g_callbacks = callbacks;
  live::AnswerModelOverride();  // stores pointers only: DllMain calls this
}
const Callbacks& callbacks() noexcept { return g_callbacks; }
std::wstring SettingsFile() {
  wchar_t path[2048]{};
  const DWORD length = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
  if (!length || length >= std::size(path)) return {};
  std::wstring file(path, length);
  file.resize(file.find_last_of(L"\\/") + 1);
  return file + L"MFGAdaUnlock.ini";
}

// A game with DLSS of its own is the feed's in DirectX 11 only. 2.1.0: [SceneFeed] Force=1 gives it the others too, for
// a game played without its upscaler: the other routes read the upscaler's calls and have nothing then.
bool DlssElsewhere() noexcept {
  if (live::Config().force) return false;
  return live::GameHasDlss() && (g_dlss_in_12 || (single_overlay::graphics_api::Seen() & single_overlay::graphics_api::kD3D11) == 0);
}
bool Wanted() noexcept { return AskedFor() && !InsideLoader() && live::Wanted() && !DlssElsewhere(); }
const char* Refusal() noexcept {
  if (!AskedFor()) return "switched_off";
  if (InsideLoader()) return "loader_lock";
  return live::Wanted() && DlssElsewhere() ? "game_inputs_on_disk" : live::Refusal();
}
void OnNgxEvaluate11(void* context, const void* parameters) noexcept {
  if (!Wanted()) return;
  inputs::OnDlssEvaluate11(static_cast<ID3D11DeviceContext*>(context), static_cast<const NVSDK_NGX_Parameter*>(parameters));
}

void OnDevice12(ID3D12Device* device) noexcept {
  if (device == nullptr || single_overlay::gInsideOverlay || !AskedFor() || InsideLoader()) return;
  single_overlay::graphics_api::Note(single_overlay::graphics_api::kD3D12);
  if (live::GameHasDlss() && !SeatChainUp() && !g_xemfg_chain) g_dlss_in_12 = true;
  if (!Wanted()) {
    SubscribeForDlssGame();
    return;
  }
  ComPtr<ID3D12Device> native;
  if (!single_overlay::native::Unwrap(device, native) || !native) return;
  if (!Xemfg()) InstallFactoryHooks();
  live::OnDeviceD3D12(native.Get());
  StartWatcher();
}
bool DlssgStarted() noexcept { return ::scene_feed::seat_dlssg::Started(); }
void OnDevice11() noexcept {
  if (single_overlay::gInsideOverlay || !AskedFor() || InsideLoader()) return;
  single_overlay::graphics_api::Note(single_overlay::graphics_api::kD3D11);
  if (!Wanted()) return;
  if (!Xemfg()) InstallFactoryHooks();
  if (live::GameHasDlss()) live::BeforeNgxD3D11Init();  // the game starts NGX next, and NGX keeps the first model it loads
  StartWatcher();
}

bool Create11(IDXGIFactory* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain** chain, HRESULT& result) noexcept {
  if (single_overlay::gInsideOverlay || device == nullptr || !Wanted()) return false;
  ComPtr<ID3D11Device> given, native;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&given))) || !single_overlay::native::Unwrap(given.Get(), native) || !native)
    return false;
  single_overlay::graphics_api::Note(single_overlay::graphics_api::kD3D11);
  const bool taken = live::CreateD3D11(factory, native.Get(), window, desc, fullscreen, chain, result);
  if (taken && g_callbacks.discover_ngx != nullptr) g_callbacks.discover_ngx();  // before the game's next call to NGX
  return taken;
}
bool Feeds12(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc) noexcept {
  if (queue == nullptr || !XemfgArmed()) return false;
  ComPtr<ID3D12CommandQueue> native;
  if (!single_overlay::native::Unwrap(queue, native) || !native) return false;
  return live::SeatForD3D12(native.Get(), window, desc) == policy::Seat::eXemfg;
}
bool XemfgArmed() noexcept { return Xemfg() && Wanted(); }
void BeforePresent(IDXGISwapChain* chain, IUnknown* queue, bool partial) noexcept {
  if (!XemfgArmed()) return;
  if (partial) {
    live::PartialPresent(chain);
    return;
  }
  ComPtr<ID3D12CommandQueue> native;
  if (!single_overlay::native::Unwrap(queue, native) || !native) return;
  g_xemfg_chain = true;
  live::PresentImage(chain, nullptr);
  live::BeforePresent(chain, native.Get(), policy::Seat::eXemfg);
}
void AfterPresent(IDXGISwapChain* chain, HRESULT result) noexcept {
  if (XemfgArmed()) live::AfterPresent(chain, result);
}
bool Resizing(IDXGISwapChain* chain) noexcept { return !XemfgArmed() || live::Resizing(chain); }
void Resized(IDXGISwapChain* chain, HRESULT result) noexcept {
  if (XemfgArmed()) live::Resized(chain, result);
}
void ColorSpace(IDXGISwapChain* chain, DXGI_COLOR_SPACE_TYPE space) noexcept {
  if (XemfgArmed()) live::ColorSpace(chain, space);
}
void Detach(IDXGISwapChain* chain) noexcept {
  if (!XemfgArmed()) return;
  live::Detach(chain);
  g_xemfg_chain = false;
}

void DlssPresetChanged() noexcept { ::scene_feed::seat_dlssg::ResendDlssOptions(); }
void NotePresented(uint32_t presented) noexcept { g_presented.store(presented); }

Status Read() noexcept {
  Status out;
  out.wanted = Wanted();
  out.refusal = Refusal();
  const live::Status status = AskedFor() && !InsideLoader() ? live::Snapshot() : live::Status{};
  out.refusal_file = status.refusalFile;
  if (!out.wanted) return out;
  out.start_why = status.dlssgStartWhy;
  out.vulkan = status.vulkan;
  out.depth_empty = status.depthEmpty;
  out.speed_fps = status.gameSpeedFps;
  out.speed_held = status.gameSpeedFps != 0 && status.gameSpeedSwitch && status.gameSpeedMod[0] == '\0';
  out.speed_mod = status.gameSpeedMod;
  out.dlssg_seat = SeatChainUp() && status.seat == policy::Seat::eDlssg;
  out.xemfg_seat = g_xemfg_chain && status.seat == policy::Seat::eXemfg;
  out.bridged = status.bridged;
  out.depth = status.depth;
  out.generation_off = out.dlssg_seat && !status.frameGenerationSwitch;
  out.feeding = (status.fedFrames != 0 || (out.generation_off && status.depth)) && status.motion != policy::MotionSource::eNone;
  out.seat_why = ChainWhy()[0] != '\0' ? ChainWhy() : status.dlssgFilesWhy[0] != '\0' ? status.dlssgFilesWhy : status.seatWhy;
  const auto runtime = inputs::Runtime(status.gameInput != 0 ? status.gameInput : status.gameFrameGeneration);
  out.inputs = RuntimeTitle(runtime);
  switch (status.motion) {
    case policy::MotionSource::eVelocity: out.motion = 1; break;
    case policy::MotionSource::ePicture: out.motion = 3; break;
    case policy::MotionSource::eZero: out.motion = 4; break;
    default: break;
  }
  if (runtime != inputs::Runtime::eNone && out.motion == 1) out.motion = 2;
  static_assert(sizeof(out.decoding) >= sizeof(status.decoding));
  std::memcpy(out.decoding, status.decoding, sizeof(status.decoding));
  out.width = status.width;
  out.height = status.height;
  out.frames = status.fedFrames;
  out.dlss_wanted = status.dlssSwitch;
  out.dlss_running = status.dlss == policy::DlssState::eRunning;
  out.dlss_replaces_upscaler = status.gameReplaced != 0 && status.gameResolution != 0;
  out.dlss_why = status.dlssWhy;
  out.render_width = status.dlssRenderWidth;
  out.render_height = status.dlssRenderHeight;
  out.output_width = status.dlssOutputWidth;
  out.output_height = status.dlssOutputHeight;
  out.game_sets_resolution = status.gameResolution != 0;
  out.resolution_why = status.resolutionWhy;
  out.engine_resolution = status.engineResolution;
  out.shown = g_presented.load();
  return out;
}
std::string Describe() {
  if (!AskedFor()) return "off";
  const Status s = Read();
  if (!s.wanted) {
    std::string text = std::string("not used: ") + s.refusal + (*s.refusal_file ? std::string(" (") + s.refusal_file + ")" : std::string());
    if (g_subscribed) {
      const auto game = inputs::Snapshot();
      text += "; the game's FSR/XeSS calls read for the game's DLSS route: " +
              std::to_string(game.calls[size_t(inputs::Runtime::eFsr)] + game.calls[size_t(inputs::Runtime::eFsr2)] +
                             game.calls[size_t(inputs::Runtime::eFsr3)] + game.calls[size_t(inputs::Runtime::eXess)]);
    }
    return text;
  }
  static constexpr const char* kMotion[] = {"none", "game", "game's upscaler", "picture camera", "zero"};
  const auto size = [](uint32_t w, uint32_t h) { return std::to_string(w) + "x" + std::to_string(h); };
  std::string text = s.dlssg_seat ? "DLSS-G seat" : s.xemfg_seat ? "XeMFG seat" : std::string("no generator (") + s.seat_why + ")";
  if (s.bridged) text += s.vulkan ? ", Vulkan through DirectX 12" : ", DirectX 11 through DirectX 12";
  if (*s.start_why) text += std::string(" (start failed at ") + s.start_why + ")";
  if (s.depth_empty) text += ", the game draws no depth (2D)";
  if (s.speed_fps != 0) text += ", game speed right up to " + std::to_string(s.speed_fps) + " FPS (" + (s.speed_held ? "held" : *s.speed_mod ? s.speed_mod : "not held") + ")";
  text += std::string("; inputs ") + (*s.inputs ? s.inputs : "found while the game draws") + ", depth " + (s.depth ? "yes" : "no") +
          ", vectors " + kMotion[s.motion] + (s.decoding[0] ? std::string(" (") + s.decoding + ")" : "") + ", " +
          size(s.width, s.height) + ", frames fed " + std::to_string(s.frames);
  text += std::string("; DLSS ") + (!s.dlss_wanted ? "switched off" : s.dlss_running ? "running " : "not running: ") +
          (!s.dlss_wanted ? std::string() : s.dlss_running ? size(s.render_width, s.render_height) + " -> " + size(s.output_width, s.output_height) +
                                                                (s.dlss_replaces_upscaler ? " in the game's upscaler's place" : "")
                                                          : std::string(s.dlss_why)) +
          "; resolution " + s.resolution_why;
  text += "; frames shown per game frame " + std::to_string(s.shown);
  const auto seat = ::scene_feed::seat_dlssg::Snapshot();
  if (seat.started) text += "; Streamline status " + std::to_string(seat.statusBits) + ", tagged " + std::to_string(seat.tagged);
  return text;
}
}  // namespace mfgunlock::scenefeed
