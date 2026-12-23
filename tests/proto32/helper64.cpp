// SPDX-License-Identifier: MIT
// 32-bit prototype, stage 0: the 64-bit half. It makes the textures the game draws into, runs DLSS-G on them through
// NVIDIA's Streamline and presents on the game's window (or a window of its own over it).
//   helper64.exe <game pid> <folder with sl.interposer.dll>
#include "link.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;
using namespace proto32;
namespace {
FILE* gLog;
Shared* gShared;
void Log(const char* format, ...) {
  static const ULONGLONG first = GetTickCount64(); std::fprintf(gLog, "%7.2f ", double(GetTickCount64() - first) / 1000);
  va_list a; va_start(a, format); std::vfprintf(gLog, format, a); va_end(a); std::fputc('\n', gLog); std::fflush(gLog);
}
[[noreturn]] void Fail(const char* what, uint32_t code = 0) { char t[128]; sprintf_s(t, "%s 0x%08X", what, code); throw std::runtime_error(t); }
void Check(HRESULT hr, const char* what) { if (FAILED(hr)) Fail(what, uint32_t(hr)); }
void Check(sl::Result r, const char* what) { if (r != sl::Result::eOk) Fail(what, uint32_t(r)); }
std::atomic<int> gApiErrors{0}, gLastApiError{0};
void ApiError(const sl::APIError& e) { ++gApiErrors; gLastApiError = int(e.hres); }
double Ms(int64_t ticks) { static LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }(); return double(ticks) * 1000.0 / double(f.QuadPart); }
int64_t Now() { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM p, LPARAM l) { return m == WM_MOUSEACTIVATE ? MA_NOACTIVATE : DefWindowProcW(w, m, p, l); }

struct Streamline {
  PFun_slInit* init; PFun_slShutdown* shutdown; PFun_slSetD3DDevice* setDevice; PFun_slUpgradeInterface* upgrade;
  PFun_slIsFeatureSupported* supported; PFun_slGetFeatureFunction* function; PFun_slGetNewFrameToken* token;
  PFun_slSetConstants* constants; PFun_slSetTagForFrame* tag;
  PFun_slDLSSGSetOptions* options; PFun_slDLSSGGetState* state; PFun_slReflexSetOptions* reflex; PFun_slReflexSleep* sleep; PFun_slPCLSetMarker* marker;
  sl::FrameToken* frame = nullptr;
  uint32_t index = 0;
  bool on = false;
  const sl::ViewportHandle viewport{0};

  void Start(const std::wstring& folder) {
    const HMODULE module = LoadLibraryExW((folder + L"\\sl.interposer.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) Fail("sl.interposer.dll", GetLastError());
    const auto get = [&](auto*& out, const char* name) { out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(GetProcAddress(module, name)); if (!out) Fail(name); };
    get(init, "slInit"); get(shutdown, "slShutdown"); get(setDevice, "slSetD3DDevice"); get(upgrade, "slUpgradeInterface"); get(supported, "slIsFeatureSupported");
    get(function, "slGetFeatureFunction"); get(token, "slGetNewFrameToken"); get(constants, "slSetConstants"); get(tag, "slSetTagForFrame");
    static const sl::Feature features[]{sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    static const wchar_t* paths[1]; paths[0] = folder.c_str();
    sl::Preferences p{};
    p.logLevel = GetEnvironmentVariableW(L"PROTO32_VERBOSE", nullptr, 0) ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
    p.logMessageCallback = [](sl::LogType type, const char* text) { static const bool all = GetEnvironmentVariableW(L"PROTO32_VERBOSE", nullptr, 0) != 0; if (all || type != sl::LogType::eInfo) std::fprintf(gLog, "streamline: %s", text); };
    p.pathsToPlugins = paths; p.numPathsToPlugins = 1;
    p.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    p.featuresToLoad = features; p.numFeaturesToLoad = uint32_t(std::size(features));
    p.engine = sl::EngineType::eCustom; p.engineVersion = "1.0"; p.projectId = "5b0b2d5e-6c0c-4a57-9d1b-3a2f0c6e3201";
    p.renderAPI = sl::RenderAPI::eD3D12;
    Check(init(p, sl::kSDKVersion), "slInit");
  }
  void Device(ID3D12Device* device, LUID luid) {
    sl::AdapterInfo adapter{};
    adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid); adapter.deviceLUIDSizeInBytes = sizeof(luid);
    Check(supported(sl::kFeatureDLSS_G, adapter), "DLSS-G is not supported");
    Check(setDevice(device), "slSetD3DDevice");
    const auto get = [&](sl::Feature f, const char* name, auto*& out) { void* p{}; Check(function(f, name, p), name); out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(p); };
    get(sl::kFeatureDLSS_G, "slDLSSGSetOptions", options); get(sl::kFeatureDLSS_G, "slDLSSGGetState", state);
    get(sl::kFeatureReflex, "slReflexSetOptions", reflex); get(sl::kFeatureReflex, "slReflexSleep", sleep); get(sl::kFeaturePCL, "slPCLSetMarker", marker);
    sl::ReflexOptions r{}; r.mode = sl::ReflexMode::eLowLatency;
    Check(reflex(r), "slReflexSetOptions");
  }
  void Mark(sl::PCLMarker m) { if (frame) marker(m, *frame); }
  void Begin(bool pace) { const uint32_t next = ++index; Check(token(frame, &next), "slGetNewFrameToken"); if (pace) sleep(*frame); Mark(sl::PCLMarker::eSimulationStart); }
  void Generate(bool want) {
    sl::DLSSGOptions o{}; o.mode = want ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff; o.numFramesToGenerate = 1;
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff; o.onErrorCallback = &ApiError;
    Check(options(viewport, o), "slDLSSGSetOptions"); on = want;
  }
  void Constants(uint32_t width, uint32_t height, bool reset) {
    const float fov = 1.0f, aspect = float(width) / float(height), near_ = 0.1f, far_ = 1000.0f, y = 1.0f / std::tan(fov / 2), x = y / aspect;
    const float a = far_ / (far_ - near_), b = -near_ * a;
    const auto rows = [](sl::float4 r0, sl::float4 r1, sl::float4 r2, sl::float4 r3) { sl::float4x4 m; m[0] = r0; m[1] = r1; m[2] = r2; m[3] = r3; return m; };
    const auto one = rows({1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1});
    sl::Constants c{};
    c.cameraViewToClip = rows({x, 0, 0, 0}, {0, y, 0, 0}, {0, 0, a, 1}, {0, 0, b, 0});
    c.clipToCameraView = rows({1 / x, 0, 0, 0}, {0, 1 / y, 0, 0}, {0, 0, 0, 1 / b}, {0, 0, 1, -a / b});
    c.clipToLensClip = c.clipToPrevClip = c.prevClipToClip = one;
    c.jitterOffset = {0, 0}; c.mvecScale = {1.0f / float(width), 1.0f / float(height)}; c.cameraPinholeOffset = {0, 0};
    c.cameraPos = {0, 0, 0}; c.cameraUp = {0, 1, 0}; c.cameraRight = {1, 0, 0}; c.cameraFwd = {0, 0, 1};
    c.cameraNear = near_; c.cameraFar = far_; c.cameraFOV = fov; c.cameraAspectRatio = aspect; c.motionVectorsInvalidValue = 0;
    c.depthInverted = c.motionVectors3D = c.orthographicProjection = c.motionVectorsDilated = c.motionVectorsJittered = sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue; c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    Check(constants(c, *frame, viewport), "slSetConstants");
  }
};

struct Helper {
  Streamline sl;
  HANDLE game = nullptr;
  HWND target = nullptr, window = nullptr, own = nullptr;
  ComPtr<IDXGIFactory6> factory;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<IDXGISwapChain3> chain;
  ComPtr<ID3D12Fence> ready, released, idle;
  uint64_t idleValue = 0;
  struct Recording { ComPtr<ID3D12CommandAllocator> memory; ComPtr<ID3D12GraphicsCommandList> list; uint64_t done = 0; } recordings[kSlots];
  struct Slot { ComPtr<ID3D12Resource> color, motion, depth; } slots[kSlots];
  ComPtr<ID3D12Resource> motion, depth;
  bool tearing = false;
  uint32_t fresh = 0;                                         // frames since the textures were made

  void Wait(uint64_t value) { if (idle->GetCompletedValue() < value) Check(idle->SetEventOnCompletion(value, nullptr), "wait"); }
  void Drain() { Check(queue->Signal(idle.Get(), ++idleValue), "Signal"); Wait(idleValue); }
  uint64_t Give(ID3D12DeviceChild* object) {
    HANDLE mine{}, theirs{};
    Check(device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &mine), "CreateSharedHandle");
    const BOOL ok = DuplicateHandle(GetCurrentProcess(), mine, game, &theirs, 0, FALSE, DUPLICATE_SAME_ACCESS);
    const DWORD error = GetLastError(); CloseHandle(mine);
    if (!ok) Fail("DuplicateHandle", error);
    return uint64_t(reinterpret_cast<uintptr_t>(theirs));
  }
  ComPtr<ID3D12Resource> Texture(DXGI_FORMAT format, uint32_t width, uint32_t height, bool shared) {
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
      shared ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS : D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> out;
    Check(device->CreateCommittedResource(&heap, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &d,
      shared ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&out)), "texture");
    return out;
  }
  void Window() {
    window = target;
    if (gShared->mode == uint32_t(Mode::eDirect)) return;
    WNDCLASSW c{}; c.lpfnWndProc = Proc; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"mfgunlock-proto32-helper";
    RegisterClassW(&c);
    RECT r{}; GetClientRect(target, &r);
    if (gShared->mode == uint32_t(Mode::eChild))
      // Disabled: the mouse goes to the game's window behind it.
      own = CreateWindowExW(WS_EX_NOPARENTNOTIFY, c.lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED, 0, 0, r.right, r.bottom, target, nullptr, c.hInstance, nullptr);
    else {
      POINT p{}; ClientToScreen(target, &p);
      own = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW, c.lpszClassName, L"", WS_POPUP, p.x, p.y, r.right, r.bottom, target, nullptr, c.hInstance, nullptr);
      if (own) { SetLayeredWindowAttributes(own, 0, 255, LWA_ALPHA); ShowWindow(own, SW_SHOWNOACTIVATE); }
    }
    if (!own) Fail("CreateWindowEx", GetLastError());
    window = own;
  }
  void Follow() {                                             // the overlay goes where the game's window goes
    if (gShared->mode != uint32_t(Mode::eOverlay)) return;
    RECT r{}, now{}; POINT p{}; GetClientRect(target, &r); ClientToScreen(target, &p); GetWindowRect(own, &now);
    const bool hide = IsIconic(target) || !IsWindowVisible(target);
    if (hide != !IsWindowVisible(own)) ShowWindow(own, hide ? SW_HIDE : SW_SHOWNOACTIVATE);
    if (!hide && (now.left != p.x || now.top != p.y)) SetWindowPos(own, nullptr, p.x, p.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  }
  void Start(const std::wstring& folder) {
    Log("starting"); sl.Start(folder); Log("slInit done");
    LUID luid; memcpy(&luid, gShared->luid, sizeof(luid));
    ComPtr<IDXGIAdapter1> adapter;
    Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "factory");
    Check(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)), "the game's adapter");
    Check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "device");
    BOOL allowed{}; factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowed, sizeof(allowed)); tearing = allowed && !GetEnvironmentVariableW(L"PROTO32_NOTEAR", nullptr, 0);
    Log("device made"); sl.Device(device.Get(), luid); Log("slSetD3DDevice and the functions done");
    ID3D12Device* proxy = device.Get();
    Check(sl.upgrade(reinterpret_cast<void**>(&proxy)), "slUpgradeInterface(device)");
    D3D12_COMMAND_QUEUE_DESC q{}; q.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    Check(proxy->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "queue");
    for (auto& r : recordings) {
      Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.memory)), "allocator");
      Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.memory.Get(), nullptr, IID_PPV_ARGS(&r.list)), "list"); r.list->Close();
    }
    Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&idle)), "fence");
    Check(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&ready)), "shared fence");
    Check(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&released)), "shared fence");
    gShared->readyFence = Give(ready.Get()); gShared->releasedFence = Give(released.Get());
    Window();
  }
  // New textures for the size the game asked for, and the chain at that size.
  void Resize() {
    const uint32_t ask = gShared->askSerial.load();
    const uint32_t width = gShared->askWidth, height = gShared->askHeight;
    if (sl.on) { sl.Generate(false); }
    Drain();
    if (own) SetWindowPos(own, nullptr, 0, 0, int(width), int(height), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    const UINT flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (!chain) {
      IDXGIFactory2* proxy = nullptr; Check(factory.CopyTo(&proxy), "factory");
      Check(sl.upgrade(reinterpret_cast<void**>(&proxy)), "slUpgradeInterface(factory)");
      const DXGI_SWAP_CHAIN_DESC1 d{width, height, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, kSlots, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, flags};
      ComPtr<IDXGISwapChain1> made;
      Check(proxy->CreateSwapChainForHwnd(queue.Get(), window, &d, nullptr, nullptr, &made), "CreateSwapChainForHwnd");
      Check(made.As(&chain), "swap chain 3");
      Log("swap chain made on %s window %p, %ux%u, tearing=%d", own ? "a helper's" : "the game's", (void*)window, width, height, int(tearing));
    } else Check(chain->ResizeBuffers(kSlots, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, flags), "ResizeBuffers");
    motion = Texture(DXGI_FORMAT_R16G16_FLOAT, width, height, false); depth = Texture(DXGI_FORMAT_R32_FLOAT, width, height, false);
    for (uint32_t i = 0; i < kSlots; ++i) {
      slots[i] = {Texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, true), Texture(DXGI_FORMAT_R16G16_FLOAT, width, height, true), Texture(DXGI_FORMAT_R32_FLOAT, width, height, true)};
      gShared->textures[i] = {Give(slots[i].color.Get()), Give(slots[i].motion.Get()), Give(slots[i].depth.Get())};
    }
    gShared->width = width; gShared->height = height; fresh = 0;
    gShared->serial.store(ask);
  }
  uint32_t Present(uint64_t number) {
    const uint32_t slot = uint32_t(number % kSlots);
    auto& r = recordings[slot]; auto& s = slots[slot];
    sl.Mark(sl::PCLMarker::eSimulationEnd); sl.Mark(sl::PCLMarker::eRenderSubmitStart);
    Wait(r.done);
    Check(r.memory->Reset(), "reset"); Check(r.list->Reset(r.memory.Get(), nullptr), "reset list");
    ComPtr<ID3D12Resource> back; Check(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)), "GetBuffer");
    const auto barrier = [](ID3D12Resource* t, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
      D3D12_RESOURCE_BARRIER x{}; x.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b}; return x; };
    constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; constexpr auto kDest = D3D12_RESOURCE_STATE_COPY_DEST;
    const D3D12_RESOURCE_BARRIER in[]{barrier(back.Get(), D3D12_RESOURCE_STATE_PRESENT, kDest), barrier(motion.Get(), kRead, kDest), barrier(depth.Get(), kRead, kDest)};
    r.list->ResourceBarrier(3, in);
    r.list->CopyResource(back.Get(), s.color.Get()); r.list->CopyResource(motion.Get(), s.motion.Get()); r.list->CopyResource(depth.Get(), s.depth.Get());
    const D3D12_RESOURCE_BARRIER out[]{barrier(back.Get(), kDest, D3D12_RESOURCE_STATE_PRESENT), barrier(motion.Get(), kDest, kRead), barrier(depth.Get(), kDest, kRead)};
    r.list->ResourceBarrier(3, out);
    sl.Constants(gShared->width, gShared->height, fresh == 0);
    sl::Extent extent{}; extent.width = gShared->width; extent.height = gShared->height;
    sl::Resource d(sl::ResourceType::eTex2d, depth.Get(), uint32_t(kRead)), m(sl::ResourceType::eTex2d, motion.Get(), uint32_t(kRead)); d.flags = m.flags = 0;
    const sl::ResourceTag tags[]{{&d, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent}, {&m, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent}};
    Check(sl.tag(*sl.frame, sl.viewport, tags, 2, r.list.Get()), "slSetTagForFrame");
    Check(r.list->Close(), "close");
    Check(queue->Wait(ready.Get(), number), "queue wait");
    ID3D12CommandList* const lists[]{r.list.Get()}; queue->ExecuteCommandLists(1, lists);
    Check(queue->Signal(released.Get(), number), "release"); Check(queue->Signal(idle.Get(), ++idleValue), "signal"); r.done = idleValue;
    const bool want = gShared->generate && ++fresh >= 3 && !IsIconic(target);
    if (want != sl.on) sl.Generate(want);
    sl.Mark(sl::PCLMarker::eRenderSubmitEnd); sl.Mark(sl::PCLMarker::ePresentStart);
    const HRESULT hr = chain->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    sl.Mark(sl::PCLMarker::ePresentEnd);
    if (FAILED(hr)) Fail("Present", uint32_t(hr));
    sl::DLSSGState state{}; Check(sl.state(sl.viewport, state, nullptr), "slDLSSGGetState");
    if (state.status != last) { last = state.status; Log("DLSS-G status 0x%X", uint32_t(last)); }
    return state.numFramesActuallyPresented;
  }
  sl::DLSSGStatus last = sl::DLSSGStatus::eOk;
  void Run(HANDLE event) {
    const HANDLE waits[]{event, game};
    uint64_t next = 1; uint32_t frames = 0, shown = 0, away = 0; int64_t second = Now();
    std::vector<double> wakes, presents;
    double worstGap = 0; int64_t lastFrame = 0;
    sl.Begin(false);
    for (;;) {
      const DWORD got = MsgWaitForMultipleObjects(2, waits, FALSE, 500, QS_ALLINPUT);
      for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) { TranslateMessage(&m); DispatchMessageW(&m); }
      if (got == WAIT_OBJECT_0 + 1) { Log("the game's process ended"); break; }
      if (gShared->quit.load()) { Log("the game asked to stop"); break; }
      Follow();
      if (gShared->askSerial.load() != gShared->serial.load()) { Resize(); Log("size %ux%u ready (%u)", gShared->width, gShared->height, gShared->serial.load()); }
      while (gShared->submitted.load() >= next) {
        const int64_t woke = Now();
        wakes.push_back(Ms(woke - gShared->submittedAt[next % kSlots]));
        if (lastFrame) worstGap = (std::max)(worstGap, Ms(woke - lastFrame)); lastFrame = woke;
        shown += Present(next); ++frames;
        away += GetForegroundWindow() != target;            // DLSS-G stops by itself while the window has no focus
        presents.push_back(Ms(Now() - woke));
        sl.Begin(true);
        gShared->done.store(next++); SetEvent(doneEvent);
        if (gShared->askSerial.load() != gShared->serial.load()) SetEvent(event);
      }
      if (const double ms = Ms(Now() - second); ms >= 1000) {
        std::sort(wakes.begin(), wakes.end()); std::sort(presents.begin(), presents.end());
        const auto at = [](const std::vector<double>& v, double p) { return v.empty() ? 0.0 : v[size_t(double(v.size() - 1) * p)]; };
        Log("STAT game=%.1f shown=%.1f on=%d errors=%d(0x%08X) hand-over ms p50=%.3f p99=%.3f present ms p50=%.2f p99=%.2f gap=%.1f away=%u", frames * 1000 / ms, shown * 1000 / ms,
          int(sl.on), gApiErrors.load(), unsigned(gLastApiError.load()), at(wakes, 0.5), at(wakes, 0.99), at(presents, 0.5), at(presents, 0.99), worstGap, away);
        frames = shown = away = 0; worstGap = 0; wakes.clear(); presents.clear(); second = Now();
      }
    }
  }
  HANDLE doneEvent = nullptr;
  void Stop() {
    ready->Signal(UINT64_MAX - 1);                            // a game that died never raises it: nothing of ours may wait on
    if (sl.on) sl.Generate(false);
    Drain(); chain.Reset(); Drain();
    if (own) DestroyWindow(own);
    Log("slShutdown %u", uint32_t(sl.shutdown()));
  }
};
}
int wmain(int argc, wchar_t** argv) {
  if (argc < 4) return 2;
  _wfopen_s(&gLog, argv[3], L"w"); if (!gLog) return 2;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const uint32_t pid = uint32_t(_wtoi(argv[1]));
  wchar_t name[64];
  Name(name, L"map", pid); const HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
  gShared = map ? static_cast<Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared))) : nullptr;
  Name(name, L"frame", pid); const HANDLE frame = OpenEventW(EVENT_ALL_ACCESS, FALSE, name);
  Name(name, L"done", pid); const HANDLE done = OpenEventW(EVENT_ALL_ACCESS, FALSE, name);
  if (!gShared || !frame || !done || gShared->version != kVersion) return 3;
  int code = 0;
  static Helper helper;
  try {
    helper.game = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, pid); if (!helper.game) Fail("OpenProcess", GetLastError());
    helper.target = reinterpret_cast<HWND>(uintptr_t(gShared->window)); helper.doneEvent = done;
    helper.Start(argv[2]); Log("started"); SetEvent(frame);
    helper.Run(frame); helper.Stop(); Log("END ok");
  } catch (const std::exception& e) {
    Log("FAILED %s", e.what()); strcpy_s(gShared->why, e.what()); gShared->failed.store(1); SetEvent(done); code = 1;
  }
  std::fclose(gLog);
  TerminateProcess(GetCurrentProcess(), UINT(code));          // nothing of Streamline's left to unwind
}
