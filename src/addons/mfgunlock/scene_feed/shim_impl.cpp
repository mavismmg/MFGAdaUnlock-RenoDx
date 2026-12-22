// SPDX-License-Identifier: MIT
// What the scene feed (vendor/) asks of the program it was written for, answered by MFG Unlock.
#include "ampere_provider_arch.h"
#include "caller_scoped_import.h"
#include "dlssg_preset.h"
#include "latency_probe.h"
#include "optiscaler_host.h"
#include "optiscaler_plugin.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "present_counter.h"
#include "scene_feed/live_opti.h"
#include "scene_feed/opti_ngx.h"
#include "session_diagnostics.h"
#include "single_module.h"
#include "ui_host.h"
#include "xess/d3d12_host.h"
#include "../feed_host.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>

namespace host = mfgunlock::scenefeed;
using Microsoft::WRL::ComPtr;

namespace single_module {
HMODULE Self() noexcept {
  static const HMODULE self = [] {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Self), &module);
    return module;
  }();
  return self;
}
HMODULE LoadSystemModule(const wchar_t* basename) noexcept {
  if (basename == nullptr || wcspbrk(basename, L"\\/") != nullptr) return nullptr;
  wchar_t path[MAX_PATH + 64]{};
  const UINT n = GetSystemDirectoryW(path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH || wcscat_s(path, L"\\") != 0 || wcscat_s(path, basename) != 0) return nullptr;
  return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}
void Log(const wchar_t* text) noexcept {
  if (text != nullptr && host::callbacks().log != nullptr) host::callbacks().log(text);
}
}  // namespace single_module

namespace standalone_ui {
std::wstring SettingsPath(const char*) { return host::SettingsFile(); }
}  // namespace standalone_ui

namespace optiscaler_host {
bool Detected() noexcept {
  return host::callbacks().optiscaler != nullptr && host::callbacks().optiscaler();
}
}  // namespace optiscaler_host

namespace dlssg_preset {
namespace {
struct Filter { std::atomic<uint32_t> id{0}; std::atomic<SettingFilter> call{nullptr}; };
Filter g_filters[4];
}  // namespace
bool SetSettingFilter(uint32_t id, SettingFilter call) noexcept {
  for (Filter& filter : g_filters) {
    uint32_t free = 0;
    if (filter.id.load() != id && !filter.id.compare_exchange_strong(free, id)) continue;
    filter.call.store(call);
    return true;
  }
  return false;
}
bool Prepare() noexcept { return host::callbacks().prepare_drs != nullptr && host::callbacks().prepare_drs(); }
}  // namespace dlssg_preset
int mfgunlock::scenefeed::OnDrsRead(uint32_t id, int result, void* setting, HMODULE caller) noexcept {
  for (const auto& filter : dlssg_preset::g_filters)
    if (filter.id.load() == id)
      if (const auto call = filter.call.load())
        return call(id, result, static_cast<dlssg_preset::Setting*>(setting), true, caller);
  return result;
}

// Import-table work of the original's own menu; the feed never takes that path here.
namespace caller_scoped_import {
bool Eligible(HMODULE, void**, void*, const char*) noexcept { return false; }
bool Prepare(HMODULE, void**, void*, void*, const char*, void*&) noexcept { return false; }
bool Activate(void*, void*) noexcept { return false; }
bool Deactivate(void*, void*) noexcept { return false; }
}  // namespace caller_scoped_import

namespace latency_probe {
void Marker(uint32_t, uint64_t, uint32_t) noexcept {}
void WatchInput(HWND window) noexcept;
}  // namespace latency_probe

namespace {
std::atomic<UINT> g_message{0};
std::atomic<single_overlay::MessageSeen> g_message_seen{nullptr};
std::atomic<HWND> g_window{nullptr};
LRESULT CALLBACK OnMessage(int code, WPARAM removed, LPARAM data) {
  if (code == HC_ACTION && removed == PM_REMOVE) {
    const auto* message = reinterpret_cast<const MSG*>(data);
    const UINT watched = g_message.load(std::memory_order_acquire);
    if (watched != 0 && message != nullptr && message->message == watched)
      if (const auto seen = g_message_seen.load(std::memory_order_relaxed)) seen();
  }
  return CallNextHookEx(nullptr, code, removed, data);
}
// One hook a session, on the thread of the window the feed presents to; it goes with that thread.
void HookMessages() noexcept {
  static std::mutex lock;
  static DWORD hooked = 0;
  static HHOOK hook = nullptr;
  const HWND window = g_window.load();
  if (window == nullptr || g_message.load() == 0) return;
  const DWORD thread = GetWindowThreadProcessId(window, nullptr);
  std::lock_guard guard(lock);
  if (thread == 0 || thread == hooked) return;
  if (hook != nullptr) UnhookWindowsHookEx(hook);
  hook = SetWindowsHookExW(WH_GETMESSAGE, &OnMessage, nullptr, thread);
  hooked = hook != nullptr ? thread : 0;
}
}  // namespace
void latency_probe::WatchInput(HWND window) noexcept {
  g_window.store(window);
  HookMessages();
}
void single_overlay::WatchMessage(UINT message, MessageSeen seen) noexcept {
  g_message_seen.store(seen, std::memory_order_relaxed);
  g_message.store(message, std::memory_order_release);
  HookMessages();
}

namespace frame_telemetry {
void PreferDlssgPresented(bool) noexcept {}
void SeatDlssgPresented(uint32_t presented) noexcept { host::NotePresented(presented); }
}  // namespace frame_telemetry

namespace session_diagnostics {
void SetClosingWriter(ClosingWriter) noexcept {}
}  // namespace session_diagnostics

// The GPU generation, asked of NVAPI once: which files NVIDIA's driver cache may hand over.
namespace ampere_provider_arch {
namespace {
std::once_flag g_asked;
uint32_t g_architecture = 0;
void Ask() noexcept {
  const HMODULE nvapi = single_module::LoadSystemModule(L"nvapi64.dll");
  if (nvapi == nullptr) return;
  const auto query = reinterpret_cast<void*(__cdecl*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
  if (query == nullptr) return;
  const auto initialize = reinterpret_cast<int(__cdecl*)()>(query(0x0150E828u));
  const auto enumerate = reinterpret_cast<int(__cdecl*)(void**, uint32_t*)>(query(0xE5AC921Fu));
  struct ArchInfo { uint32_t version, architecture, implementation, revision; };
  const auto arch_info = reinterpret_cast<int(__cdecl*)(void*, ArchInfo*)>(query(0xD8265D24u));
  if (initialize == nullptr || enumerate == nullptr || arch_info == nullptr || initialize() != 0) return;
  void* gpus[64]{};
  uint32_t count = 0;
  if (enumerate(gpus, &count) != 0 || count != 1) return;
  ArchInfo info{};
  info.version = uint32_t(sizeof(ArchInfo)) | (2u << 16);
  if (arch_info(gpus[0], &info) == 0) g_architecture = info.architecture;
}
}  // namespace
bool DetectAndArm() noexcept {
  std::call_once(g_asked, Ask);
  return g_architecture != 0;
}
bool Detected() noexcept { return g_architecture != 0; }
Snapshot Read() noexcept {
  Snapshot out;
  out.detected = g_architecture != 0;
  out.singleGpuArchitecture = g_architecture;
  return out;
}
}  // namespace ampere_provider_arch

namespace xess_d3d12 {
bool Enabled() noexcept { return host::callbacks().xemfg != nullptr && host::callbacks().xemfg(); }
SceneTag TagSceneFrame(ID3D12GraphicsCommandList* list, const scene_feed::live::FeedFrame& frame,
                       uint64_t& submission) noexcept {
  submission = 0;
  if (host::callbacks().xemfg_tag == nullptr || list == nullptr) return SceneTag::eIdle;
  host::XemfgFrame out;
  out.depth = frame.screenDepth != nullptr ? frame.screenDepth : frame.depth;
  out.motion = frame.screenMotion != nullptr ? frame.screenMotion : frame.motion;
  if (out.depth == nullptr || out.motion == nullptr) return SceneTag::eIdle;
  out.depth_state = out.motion_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  out.width = out.motion_width = frame.width;
  out.height = out.motion_height = frame.height;
  out.jitter_x = frame.jitterX;
  out.jitter_y = frame.jitterY;
  out.reset = frame.reset;
  out.reversed = frame.reversed;
  out.vertical_fov = frame.generatorFov > 0.0f ? frame.generatorFov : 0.0f;
  return host::callbacks().xemfg_tag(list, out, submission) ? SceneTag::eTagged : SceneTag::eIdle;
}
void CancelSceneFrame(uint64_t submission) noexcept {
  if (submission != 0 && host::callbacks().xemfg_cancel != nullptr) host::callbacks().xemfg_cancel(submission);
}
}  // namespace xess_d3d12

// OptiScaler's plugin route of the feed (its FG input, its upscaler): never offered here.
namespace scene_feed::opti_ngx {
struct Session {};
bool Available() noexcept { return false; }
Session* Open(ID3D12Device*) noexcept { return nullptr; }
bool Changing(const Session&, const OptiUpscale&) noexcept { return false; }
const char* Evaluate(Session&, const OptiUpscale&, uint32_t, uint32_t) noexcept { return "no_optiscaler"; }
bool Release(Session&) noexcept { return true; }
void Close(Session*& session) noexcept { session = nullptr; }
}  // namespace scene_feed::opti_ngx

namespace scene_feed::live_opti {
bool Registered() noexcept { return false; }
uint32_t Features() noexcept { return 0; }
bool SameObject(IUnknown* a, IUnknown* b) noexcept {
  if (a == nullptr || b == nullptr) return false;
  if (a == b) return true;
  ComPtr<IUnknown> first, second;
  return SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&first))) && SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&second))) &&
         first.Get() == second.Get();
}
bool QueueDevice::Matches(IUnknown* other, bool& via_base) noexcept {
  via_base = false;
  return SameObject(reported_.Get(), other);
}
bool DirectNode(const D3D12_COMMAND_QUEUE_DESC&, UINT) noexcept { return false; }
const char* CheckPresent(const OptiFgPresent&, QueueDevice&, ID3D12CommandQueue*, ID3D12Fence*, uint64_t&,
                         PresentCheck&) noexcept { return "no_optiscaler"; }
bool UseQueue11(ID3D12CommandQueue*) noexcept { return false; }
bool HoldFrame(OptiFgFrame&) noexcept { return false; }
bool Attach11(ID3D11Device*, ID3D11DeviceContext*, IDXGISwapChain*, ID3D12Device*, ID3D12CommandQueue*, uint32_t,
              uint32_t, bool) noexcept { return false; }
void Detach11(bool) noexcept {}
void Resized11(uint32_t, uint32_t) noexcept {}
void FrameEnd11(uint32_t, uint32_t) noexcept {}
bool BeginPresent11(live::SceneColor&) noexcept { return false; }
bool FinishPresent11(bool) noexcept { return false; }
bool Capture11(live::SceneCapture&) noexcept { return false; }
bool Color11(live::SceneColor&) noexcept { return false; }
void EndFrame11() noexcept {}
void Describe11(char* text, size_t count) noexcept { if (text != nullptr && count != 0) text[0] = '\0'; }
void SceneEvent11(SceneHandler) noexcept {}
const char* SceneWhy() noexcept { return ""; }
bool TaaEvent11(const live11::TaaPass&, SceneHandler) noexcept { return false; }
bool ScaleEvent11(const live11::ColourPass&, SceneHandler, ID3D11ShaderResourceView**) noexcept { return false; }
void NoteUpscaler(const OptiFgAttach&) noexcept {}
void NoteNgx() noexcept {}
void NoteNgxResult(const char*) noexcept {}
void ForgetUpscaler() noexcept {}
bool UpscalerOffered(const char*& why) noexcept { why = "no_optiscaler"; return false; }
double UpscalerRatio(live_policy::DlssMode) noexcept { return 1.0; }
Upscaled RunUpscaler(ID3D12GraphicsCommandList*, const live::FeedFrame&, const Upscale&) noexcept { return Upscaled::eFailed; }
void ReleaseUpscaler() noexcept {}
const char* UpscalerName() noexcept { return ""; }
const char* UpscalerWhy() noexcept { return "no_optiscaler"; }
UpscaleCounts UpscalerCounts() noexcept { return {}; }
bool FillUpscale(const live::FeedFrame&, const Upscale&, ID3D12GraphicsCommandList*, OptiUpscale&, const char*& why) noexcept {
  why = "no_optiscaler";
  return false;
}
}  // namespace scene_feed::live_opti
