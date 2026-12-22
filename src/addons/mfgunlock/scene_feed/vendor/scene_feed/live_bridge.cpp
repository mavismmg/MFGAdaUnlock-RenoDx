// SceneFeed live, DirectX 11 bridge (live_bridge.h): the swap chain a DirectX 11 game holds while a DirectX 12 chain
// on its window presents its frames.
//
// Per present, on the game's presenting thread:
//   DirectX 11   the observer finishes its copies; back buffer -> shared colour; Signal(shared fence, n); Flush
//   DirectX 12   queue Wait(shared fence, n); a list: shared colour -> presentation back buffer; presentation Present
// The queue's wait is on the GPU's timeline, so the CPU never waits for DirectX 11 to finish the frame. What bounds
// the frames in flight is the ring of command allocators: one is reused only after its list has run.
//
// Shared textures rest in COMMON on the DirectX 12 side. A copy source (or a texture a shader only reads) is promoted
// from COMMON and decays back when its list ends, so no barrier is recorded for one and DirectX 11 may write it again
// once the queue has passed.
//
// Exclusive fullscreen is never asked of either real chain: the game's window goes borderless over its monitor and
// the presentation chain stretches the game's back buffer to it.
//
// Request::outputAtWindow: while the window's client area is larger than the game's back buffer the presentation
// chain has the client area's size, and the list draws the shared colour over the whole of its back buffer through
// a linear sampler instead of copying it. Whoever upscales the game's image writes over that (bridge::Color). The
// game sees its own size everywhere.
#include "scene_feed/live_bridge.h"
#include "d3d12_fence.h"
#include "scene_feed/live_d3d11.h"
#include "scene_feed/live_host.h"
#include "scene_feed/seat_dlssg.h"
#include "single_module.h"
#include "ui_host.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include "scene_feed_dxbc/stretch.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <new>
#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace scene_feed::bridge
{
namespace
{
using live_policy::Seat;

// Lists in flight on the bridge queue, which is also how many frames the game may run ahead of the GPU: DirectX 11's
// own default maximum frame latency, which nothing enforces while the hidden chain is not presented.
constexpr uint32_t kLists = 3;
// The longest a present waits for the oldest list before it gives the frame up.
constexpr DWORD kListWaitMs = 2000;
// The longest a resize or the final release waits for the queue before it lets go of what the queue used.
constexpr DWORD kIdleWaitMs = 2000;
constexpr UINT kPresentBuffers = 3;
// The reference count during the destructor: a call that arrives then must not start a second one.
constexpr ULONG kTeardownRefs = 0x40000000;
constexpr wchar_t kHiddenClass[] = L"RTXMFGSceneFeedBridgeHidden";
constexpr UINT kGameUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_BACK_BUFFER;
// Not for a chain on a window nobody sees: there is no display mode to switch, and a waitable chain throttles on
// presents the hidden chain never makes.
constexpr UINT kHiddenDropped = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
constexpr LONG_PTR kFrameStyle = WS_CAPTION | WS_THICKFRAME;
constexpr LONG_PTR kFrameExStyle = WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
// How often a present looks at the window's client area (Request::outputAtWindow).
constexpr ULONGLONG kWindowCheckMs = 250;
void LogV(const wchar_t* format, va_list arguments) noexcept
{
    wchar_t line[1000] = L"SCENEFEED_LIVE bridge ";
    const size_t used = wcslen(line);
    _vsnwprintf_s(line + used, std::size(line) - used, _TRUNCATE, format, arguments);
    single_module::Log(line);
}
void Log(const wchar_t* format, ...) noexcept
{
    va_list arguments;
    va_start(arguments, format);
    LogV(format, arguments);
    va_end(arguments);
}

// Failures of a running bridge: each is logged the first time it happens in the process, never per frame.
enum Reason : uint32_t
{
    eBackBuffer = 1u << 0,
    eSignal = 1u << 1,
    eQueueWait = 1u << 2,
    eListBusy = 1u << 3,
    eRecord = 1u << 4,
    ePresentBuffer = 1u << 5,
    eRemoved = 1u << 6,
    eOpenDepth = 1u << 7,
    eOpenVelocity = 1u << 8,
    eResizeFormat = 1u << 9,
    eResizeColour = 1u << 10,
    eResizeInner = 1u << 11,
    eMismatch = 1u << 12,
    eStretch = 1u << 13,
    eSceneTextures = 1u << 14,
    eSceneSync = 1u << 15,
    eHdr10 = 1u << 16,
};
std::atomic<uint32_t> gLogged{0};
bool First(uint32_t reason) noexcept { return !(gLogged.fetch_or(reason, std::memory_order_acq_rel) & reason); }
std::atomic<uint32_t> gRefusalsLogged{0};

// ---------------------------------------------------------------- process-wide state
// One bridge per process: claimed for the whole of Create and until the chain's last reference has gone.
std::atomic<bool> gClaimed{false};
// What the feed asks for. Published before the presentation chain is created (the feed attaches from inside that
// call) and withdrawn after that chain was released.
std::atomic<bool> gActive{false};
std::atomic<ID3D12Device*> gDevice{nullptr};
// MFG Unlock: ReShade's wrapper of the device the private Streamline was started on (kept for the process with it).
ID3D12Device* gWrappedDevice = nullptr;
std::atomic<ID3D12CommandQueue*> gQueue{nullptr};

class Chain;
// The chain whose presentation chain is presenting on this thread: the feed asks for the capture from inside that
// call, while this thread holds the chain's lock.
thread_local Chain* tPresenting = nullptr;
// The chain whose scene event is calling the feed's handler on this thread (SceneEvent): the feed asks for the
// capture from inside it, as it does inside a present.
thread_local Chain* tScene = nullptr;
// The chain the game renders with, for SceneEvent, which arrives on the game's render thread with nothing of the
// bridge's in hand. Published once the chain can carry a frame and withdrawn first thing in its destructor; a scene
// event takes a reference only while the chain is not on its way out (Chain::TryAddRef).
SRWLOCK gLiveLock = SRWLOCK_INIT;
Chain* gLive = nullptr;
std::atomic<SceneHandler> gSceneHandler{nullptr};
// The observer's TAA handler (live11::SetTaaHandler, alpha.29): the live chain's TaaEvent, as SceneEvent finds it.
bool OnTaaPass(const live11::TaaPass& pass) noexcept;
// For DescribeScene.
std::atomic<uint64_t> gSceneEvents{0}, gSceneShown{0};
// The render thread's time in scene events that ran DLSS, since the last DescribeScene, in QueryPerformanceCounter
// ticks: events timed, all of their time, the feed's part of it (composition and DLSS recorded and submitted), and
// the longest event.
std::atomic<uint64_t> gSceneTimed{0}, gSceneTicks{0}, gSceneFeedTicks{0}, gSceneMaxTicks{0};

// One scene event that ran DLSS, timed until it returns whichever way it leaves.
struct SceneTime
{
    LONGLONG began = 0, feed = 0;
    SceneTime(LONGLONG began, LONGLONG feed) noexcept : began(began), feed(feed) {}
    SceneTime(const SceneTime&) = delete;
    SceneTime& operator=(const SceneTime&) = delete;
    ~SceneTime()
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const uint64_t ticks = now.QuadPart > began ? uint64_t(now.QuadPart - began) : 0;
        gSceneTimed.fetch_add(1, std::memory_order_relaxed);
        gSceneTicks.fetch_add(ticks, std::memory_order_relaxed);
        gSceneFeedTicks.fetch_add(feed > 0 ? uint64_t(feed) : 0, std::memory_order_relaxed);
        uint64_t most = gSceneMaxTicks.load(std::memory_order_relaxed);
        while (ticks > most && !gSceneMaxTicks.compare_exchange_weak(most, ticks, std::memory_order_relaxed)) {}
    }
};
std::atomic<const char*> gSceneWhy{"none"};
std::atomic<uint32_t> gSceneWidth{0}, gSceneHeight{0};

// What Describe reports. Its own lock, never held across a call out: the feed describes the bridge while it holds
// its own lock, which the presenting thread takes while it holds the chain's.
struct Summary
{
    bool valid = false;
    uint32_t width = 0, height = 0, gameFormat = 0, presentFormat = 0, samples = 0;
    uint32_t outputWidth = 0, outputHeight = 0;   // the presentation chain's size
    const char* swap = "";
    bool tearing = false, fullscreen = false;
};
SRWLOCK gSummaryLock = SRWLOCK_INIT;
Summary gSummary;
void SetSummary(const Summary& summary) noexcept
{
    AcquireSRWLockExclusive(&gSummaryLock);
    gSummary = summary;
    ReleaseSRWLockExclusive(&gSummaryLock);
}

// ---------------------------------------------------------------- small helpers
bool SupportedFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}
// The format the shared colour texture and the presentation chain use. An sRGB back buffer's bytes are already
// encoded for the display, so they are carried as they are.
DXGI_FORMAT UnormTwin(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return format;
    }
}
bool FlipEffect(DXGI_SWAP_EFFECT effect) noexcept
{
    return effect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || effect == DXGI_SWAP_EFFECT_FLIP_DISCARD;
}
const char* SwapName(DXGI_SWAP_EFFECT effect) noexcept
{
    switch (effect) {
    case DXGI_SWAP_EFFECT_DISCARD: return "discard";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "sequential";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "flip_sequential";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "flip_discard";
    default: return "other";
    }
}
bool SameLuid(const LUID& left, const LUID& right) noexcept
{
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
}
// What a zero width or height means to a swap chain: the window's client area (8 when that is empty, as for a
// minimised window).
void ClientSize(HWND window, UINT& width, UINT& height) noexcept
{
    RECT client{};
    GetClientRect(window, &client);
    width = client.right > client.left ? UINT(client.right - client.left) : 8u;
    height = client.bottom > client.top ? UINT(client.bottom - client.top) : 8u;
}
// [SceneFeed] HiddenPresent=1: the hidden chain presents too (to nothing anyone sees), for a game whose rendering
// depends on its swap chain's buffers really rotating.
bool HiddenPresentAsked() noexcept
{
    try {
        const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
        return !path.empty() && GetPrivateProfileIntW(L"SceneFeed", L"HiddenPresent", 0, path.c_str()) == 1;
    } catch (...) { return false; }
}
// The stand-in window of the hidden chain: top-level, never shown, never active. Its procedure is the system's own,
// so nothing of the bridge has to outlive it.
HWND CreateHiddenWindow(UINT width, UINT height) noexcept
{
    static const int anchor = 0;
    HMODULE instance = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&anchor), &instance))
        instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &DefWindowProcW;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kHiddenClass;
    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kHiddenClass, L"", WS_POPUP, 0, 0, int(width), int(height),
        nullptr, nullptr, instance, nullptr);
}

// The game's predicate is suspended while the bridge copies on its context: DirectX 11 predicates copies and
// resolves but not fence signals, so a predicated copy would present a stale image.
struct Unpredicated
{
    ID3D11DeviceContext* const context;
    ID3D11Predicate* predicate = nullptr;
    BOOL value = FALSE;
    explicit Unpredicated(ID3D11DeviceContext* suspended) noexcept : context(suspended)
    {
        context->GetPredication(&predicate, &value);
        if (predicate) context->SetPredication(nullptr, FALSE);
    }
    ~Unpredicated()
    {
        if (!predicate) return;
        context->SetPredication(predicate, value);
        predicate->Release();
    }
    Unpredicated(const Unpredicated&) = delete;
    Unpredicated& operator=(const Unpredicated&) = delete;
};

// ---------------------------------------------------------------- the chain the game holds
class Chain final : public IDXGISwapChain4
{
public:
    Chain() noexcept { InitializeCriticalSection(&lock_); }

    // Create's steps, in order. False: `why` names the step, Failure() its result, and the destructor undoes what
    // was reached.
    bool Init(const Request& request, const char*& why);
    HRESULT Failure() const noexcept { return failure_; }
    const live::SceneCapture& Scene() const noexcept { return scene_; }
    // The shared colour as the bridge's DirectX 12 device sees it, while the presentation chain is larger than it.
    bool Colour(live::SceneColor& out) const noexcept
    {
        out = live::SceneColor{};
        if (!scaled_ || !colour12_) return false;
        out.texture = colour12_.Get();
        out.state = D3D12_RESOURCE_STATE_COMMON;
        out.width = gameDesc_.Width;
        out.height = gameDesc_.Height;
        out.format = twin_;
        return true;
    }

    // ---- IUnknown
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    // A reference for SceneEvent, only while the last one has not gone (the destructor may be about to run).
    bool TryAddRef() noexcept
    {
        ULONG now = refs_.load(std::memory_order_acquire);
        while (now && now < kTeardownRefs)
            if (refs_.compare_exchange_weak(now, now + 1, std::memory_order_acq_rel)) return true;
        return false;
    }
    void SceneEvent() noexcept;
    bool TaaEvent(const live11::TaaPass& pass) noexcept;
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!left) {
            refs_.store(kTeardownRefs, std::memory_order_release);
            delete this;
        }
        return left;
    }
    // Only what this object implements: an interface taken from a chain behind it would let the game present past
    // the bridge.
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDXGIObject) || iid == __uuidof(IDXGIDeviceSubObject)
            || iid == __uuidof(IDXGISwapChain) || iid == __uuidof(IDXGISwapChain1) || iid == __uuidof(IDXGISwapChain2)
            || iid == __uuidof(IDXGISwapChain3) || iid == __uuidof(IDXGISwapChain4)) {
            *object = static_cast<IDXGISwapChain4*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    // ---- IDXGIObject, IDXGIDeviceSubObject: the hidden chain's, which is the DirectX 11 chain the game asked for
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override
    {
        const Call call(this);
        return hiddenChain_->SetPrivateData(name, size, data);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* unknown) override
    {
        const Call call(this);
        return hiddenChain_->SetPrivateDataInterface(name, unknown);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override
    {
        const Call call(this);
        return hiddenChain_->GetPrivateData(name, size, data);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID iid, void** parent) override
    {
        const Call call(this);
        return hiddenChain_->GetParent(iid, parent);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** device) override
    {
        const Call call(this);
        // MFG Unlock: ReShade's wrapper of the game's device, which the game holds. ReShade keeps it in the native
        // device's private data (d3d11_device.cpp); the hidden chain is made beneath ReShade and knows only the native.
        constexpr GUID reshade = {0x72299288, 0x2C68, 0x4AD8, {0x94, 0x5D, 0x2B, 0xFB, 0x5A, 0xA9, 0xC6, 0x09}};
        IUnknown* wrapped = nullptr;
        UINT size = sizeof(wrapped);
        if (device && device11_ && SUCCEEDED(device11_->GetPrivateData(reshade, &size, &wrapped)) && size == sizeof(wrapped) && wrapped)
            return wrapped->QueryInterface(iid, device);
        return hiddenChain_->GetDevice(iid, device);
    }

    // ---- IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override { return PresentFrame(sync, flags); }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT buffer, REFIID iid, void** surface) override
    {
        const Call call(this);
        return hiddenChain_->GetBuffer(buffer, iid, surface);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override
    {
        if (!fullscreen && target) return DXGI_ERROR_INVALID_CALL;
        const Lease lease(this);
        WindowChange change;
        {
            const Lock lock(this);
            change = DecideFullscreen(fullscreen != FALSE, target);
        }
        // Outside the lock: a window of another thread changes through messages to that thread, and a game's
        // handler calls back into this chain (it resizes its buffers on WM_SIZE).
        ApplyWindow(change);
        // The window changed size without a resize of the game's buffers: the next present looks at it at once.
        if (change.apply) {
            const Lock lock(this);
            windowChecked_ = 0;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override
    {
        const Call call(this);
        if (fullscreen) *fullscreen = fullscreen_ ? TRUE : FALSE;
        if (target) {
            *target = nullptr;
            if (fullscreen_) ContainingOutput(target);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override
    {
        if (!desc) return E_INVALIDARG;
        const Call call(this);
        *desc = DXGI_SWAP_CHAIN_DESC{};
        desc->BufferDesc.Width = gameDesc_.Width;
        desc->BufferDesc.Height = gameDesc_.Height;
        desc->BufferDesc.RefreshRate = fullscreenDesc_.RefreshRate;
        desc->BufferDesc.Format = gameDesc_.Format;
        desc->BufferDesc.ScanlineOrdering = fullscreenDesc_.ScanlineOrdering;
        desc->BufferDesc.Scaling = fullscreenDesc_.Scaling;
        desc->SampleDesc = gameDesc_.SampleDesc;
        desc->BufferUsage = gameDesc_.BufferUsage;
        desc->BufferCount = gameDesc_.BufferCount;
        desc->OutputWindow = window_;
        desc->Windowed = fullscreen_ ? FALSE : TRUE;
        desc->SwapEffect = gameDesc_.SwapEffect;
        desc->Flags = gameDesc_.Flags;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
    {
        return Resize(count, width, height, format, flags);
    }
    // The documented windowed behaviour, on the game's window: its client area becomes the mode's size. The hidden
    // chain's window is nobody's target.
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* mode) override
    {
        if (!mode) return DXGI_ERROR_INVALID_CALL;
        const Lease lease(this);
        bool windowed = false;
        {
            const Lock lock(this);
            windowed = !fullscreen_;
        }
        // Emulated fullscreen keeps covering its monitor: there is no display mode to change.
        if (!windowed || !mode->Width || !mode->Height || IsIconic(window_)) return S_OK;
        RECT outer{}, client{};
        if (!GetWindowRect(window_, &outer) || !GetClientRect(window_, &client)) return S_OK;
        // The frame the window has now, whatever its style, menu and DPI.
        const int width = int(mode->Width) + int(outer.right - outer.left) - int(client.right - client.left);
        const int height = int(mode->Height) + int(outer.bottom - outer.top) - int(client.bottom - client.top);
        SetWindowPos(window_, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override
    {
        if (!output) return E_INVALIDARG;
        const Call call(this);
        return ContainingOutput(output);
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* statistics) override
    {
        const Call call(this);
        return inner_->GetFrameStatistics(statistics);
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override
    {
        const Call call(this);
        return inner_->GetLastPresentCount(count);
    }

    // ---- IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override
    {
        if (!desc) return E_INVALIDARG;
        const Call call(this);
        *desc = gameDesc_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override
    {
        if (!desc) return E_INVALIDARG;
        const Call call(this);
        *desc = fullscreenDesc_;
        desc->Windowed = fullscreen_ ? FALSE : TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override
    {
        if (!window) return E_INVALIDARG;
        *window = window_;
        return S_OK;
    }
    // A chain made for a window has no core window.
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void** unknown) override
    {
        if (unknown) *unknown = nullptr;
        return DXGI_ERROR_INVALID_CALL;
    }
    // Dirty rectangles and scrolling describe the game's own chain; the whole frame is copied across.
    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS*) override
    {
        return PresentFrame(sync, flags);
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override
    {
        if (!output) return E_INVALIDARG;
        *output = nullptr;   // the bridge is never created with one
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* colour) override
    {
        if (!colour) return E_INVALIDARG;
        const Call call(this);
        background_ = *colour;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* colour) override
    {
        if (!colour) return E_INVALIDARG;
        const Call call(this);
        *colour = background_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
    {
        const Call call(this);
        return inner_->SetRotation(rotation);
    }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override
    {
        const Call call(this);
        return inner_->GetRotation(rotation);
    }

    // ---- IDXGISwapChain2
    // Remembered, not applied: the whole back buffer is presented.
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override
    {
        const Call call(this);
        if (!FlipEffect(gameDesc_.SwapEffect) || !width || !height || width > gameDesc_.Width || height > gameDesc_.Height)
            return DXGI_ERROR_INVALID_CALL;
        sourceWidth_ = width;
        sourceHeight_ = height;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override
    {
        if (!width || !height) return E_INVALIDARG;
        const Call call(this);
        *width = sourceWidth_ ? sourceWidth_ : gameDesc_.Width;
        *height = sourceHeight_ ? sourceHeight_ : gameDesc_.Height;
        return S_OK;
    }
    // Only a chain created with the waitable-object flag has a frame latency of its own.
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override
    {
        const Call call(this);
        if (!waitableAsked_ || !latency || latency > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
        if (waitable_ && latency > maxLatency_) ReleaseSemaphore(waitable_, LONG(latency - maxLatency_), nullptr);
        maxLatency_ = latency;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override
    {
        if (!latency) return E_INVALIDARG;
        const Call call(this);
        if (!waitableAsked_) return DXGI_ERROR_INVALID_CALL;
        *latency = maxLatency_;
        return S_OK;
    }
    // A handle of the caller's to the bridge's own semaphore, released once per present (the hidden chain is not
    // created waitable). Null for a chain created without the flag.
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
    {
        const Call call(this);
        HANDLE copy = nullptr;
        if (!waitable_ || !DuplicateHandle(GetCurrentProcess(), waitable_, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return nullptr;
        return copy;
    }
    // Composition chains only.
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override { return DXGI_ERROR_INVALID_CALL; }

    // ---- IDXGISwapChain3
    // A DirectX 11 game always renders to buffer 0; a flip chain still answers for itself.
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
    {
        const Call call(this);
        return FlipEffect(gameDesc_.SwapEffect) && hiddenChain3_ ? hiddenChain3_->GetCurrentBackBufferIndex() : 0;
    }
    // While converting (Request::hdr10) the game's chain is FP16 and the presentation chain HDR10: what the game asks
    // and sets is answered by the hidden chain, a real chain of the game's format, and the conversion takes the image
    // as scRGB, which is what an FP16 chain shows. Otherwise both go to the presentation chain, as before.
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE space, UINT* support) override
    {
        const Call call(this);
        if (hdr10_ && hiddenChain3_) return hiddenChain3_->CheckColorSpaceSupport(space, support);
        return inner3_->CheckColorSpaceSupport(space, support);
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE space) override
    {
        const Call call(this);
        const HRESULT hr = hdr10_ && hiddenChain3_ ? hiddenChain3_->SetColorSpace1(space) : inner3_->SetColorSpace1(space);
        if (SUCCEEDED(hr)) {
            gameSpace_ = space;
            gameSpaceSet_ = true;
        }
        return hr;
    }
    // Node masks and queues name the game's DirectX 11 device, which the presentation chain is not on.
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT*,
        IUnknown* const*) override
    {
        return Resize(count, width, height, format, flags);
    }

    // ---- IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* data) override
    {
        const Call call(this);
        return inner4_ ? inner4_->SetHDRMetaData(type, size, data) : DXGI_ERROR_UNSUPPORTED;
    }

private:
    // Keeps the object alive across a method: a game may release its last reference from another thread meanwhile.
    struct Lease
    {
        Chain* const self;
        explicit Lease(Chain* chain) noexcept : self(chain) { self->AddRef(); }
        ~Lease() { self->Release(); }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
    };
    // One method at a time. The same thread may enter again: the presentation chain's Present asks for the capture,
    // and a window message arriving inside a call may bring the game back in.
    struct Lock
    {
        CRITICAL_SECTION* const section;
        explicit Lock(Chain* chain) noexcept : section(&chain->lock_) { EnterCriticalSection(section); }
        ~Lock() { LeaveCriticalSection(section); }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;
    };
    struct Call
    {
        Lease lease;
        Lock lock;
        explicit Call(Chain* chain) noexcept : lease(chain), lock(chain) {}
    };
    // One recording of the bridge queue; its allocator is reset once the queue's own fence passed `done`.
    struct List
    {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        uint64_t done = 0;
    };
    // An observer texture as the bridge's device sees it. A handle without a resource could not be opened and is
    // not tried again until the observer makes the texture anew.
    struct Opened
    {
        ComPtr<ID3D12Resource> resource;
        HANDLE handle = nullptr;
        uint64_t generation = 0;
    };
    // Released once the queue's own fence passed `after`.
    struct Retired
    {
        ComPtr<ID3D12Resource> resource;
        uint64_t after = 0;
    };
    // What a fullscreen switch does to the game's window, decided under the lock and applied outside it.
    struct WindowChange
    {
        bool switched = false, apply = false, fullscreen = false;
        LONG_PTR styleClear = 0, styleSet = 0, exStyleClear = 0, exStyleSet = 0;
        RECT rect{};
    };

    ~Chain();

    // ---- the queue's own fence
    // A failed signal reserves a point. Retry it before resetting any allocator.
    uint64_t Mark() noexcept
    {
        const uint64_t value = ++ownValue_;
        signalPending_ = FAILED(queue_->Signal(ownFence_.Get(), value));
        return value;
    }
    bool WaitOwn(uint64_t value, DWORD milliseconds) noexcept
    {
        return d3d12_fence::Wait(ownFence_.Get(), value, ownEvent_, milliseconds);
    }
    // A timeout cannot substitute for DirectX 11 actually writing the shared texture.
    bool Drain() noexcept
    {
        if (!queue_ || !ownFence_ || !ownEvent_) return true;
        const uint64_t value = Mark();
        return !signalPending_ && WaitOwn(value, kIdleWaitMs);
    }
    void CollectRetired() noexcept
    {
        if (retired_.empty()) return;
        const uint64_t completed = ownFence_->GetCompletedValue();
        if (completed == UINT64_MAX) return;
        std::erase_if(retired_, [completed](const Retired& entry) { return entry.after <= completed; });
    }
    // The feed's lists of the last present may still read the texture: it goes once the queue has passed this point.
    void Retire(Opened& slot) noexcept
    {
        if (slot.resource) {
            const uint64_t after = Mark();
            try { retired_.push_back(Retired{slot.resource, after}); }
            catch (...) { (void)slot.resource.Detach(); }   // kept for the process rather than released early
        }
        slot = Opened{};
    }
    // The queue's next recording, open: its previous work has run.
    List* NextList() noexcept
    {
        if (signalPending_) {
            if (FAILED(queue_->Signal(ownFence_.Get(), ownValue_))) return nullptr;
            signalPending_ = false;
        }
        List& entry = lists_[nextList_];
        if (!WaitOwn(entry.done, kListWaitMs)) return nullptr;
        if (FAILED(entry.allocator->Reset()) || FAILED(entry.list->Reset(entry.allocator.Get(), nullptr))) return nullptr;
        nextList_ = (nextList_ + 1) % kLists;
        return &entry;
    }

    // ---- textures
    // The texture both devices see, made on DirectX 11 and opened on DirectX 12, and for a multisampled sRGB back
    // buffer the texture it is resolved into first (a resolve wants one format on both sides).
    HRESULT CreateColour() noexcept
    {
        colour12_.Reset();
        colour11_.Reset();
        resolve11_.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = gameDesc_.Width;
        desc.Height = gameDesc_.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = twin_;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        ComPtr<ID3D11Texture2D> texture, resolve;
        ComPtr<IDXGIResource1> resource;
        ComPtr<ID3D12Resource> opened;
        HANDLE handle = nullptr;
        HRESULT hr = device11_->CreateTexture2D(&desc, nullptr, &texture);
        if (SUCCEEDED(hr)) hr = texture.As(&resource);
        if (SUCCEEDED(hr))
            hr = resource->CreateSharedHandle(nullptr, DWORD(DXGI_SHARED_RESOURCE_READ) | DWORD(DXGI_SHARED_RESOURCE_WRITE), nullptr, &handle);
        if (SUCCEEDED(hr)) hr = device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
        if (handle) CloseHandle(handle);
        if (SUCCEEDED(hr) && gameDesc_.SampleDesc.Count > 1 && gameDesc_.Format != twin_) {
            desc.Format = gameDesc_.Format;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            desc.MiscFlags = 0;
            hr = device11_->CreateTexture2D(&desc, nullptr, &resolve);
        }
        if (FAILED(hr)) return hr;
        if (!opened) return E_FAIL;
        colour11_ = texture;
        colour12_ = opened;
        resolve11_ = resolve;
        return S_OK;
    }
    // A texture both devices see: made on DirectX 11 and shared by NT handle, opened on DirectX 12.
    HRESULT CreateShared(UINT width, UINT height, DXGI_FORMAT format, ComPtr<ID3D11Texture2D>& texture11,
        ComPtr<ID3D12Resource>& texture12) noexcept
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<IDXGIResource1> resource;
        ComPtr<ID3D12Resource> opened;
        HANDLE handle = nullptr;
        HRESULT hr = device11_->CreateTexture2D(&desc, nullptr, &texture);
        if (SUCCEEDED(hr)) hr = texture.As(&resource);
        if (SUCCEEDED(hr))
            hr = resource->CreateSharedHandle(nullptr, DWORD(DXGI_SHARED_RESOURCE_READ) | DWORD(DXGI_SHARED_RESOURCE_WRITE), nullptr, &handle);
        if (SUCCEEDED(hr)) hr = device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
        if (handle) CloseHandle(handle);
        if (FAILED(hr)) return hr;
        if (!opened) return E_FAIL;
        texture11 = texture;
        texture12 = opened;
        return S_OK;
    }
    // The scene event's two textures for a camera image of this size and format, made again when either changed: the
    // image's copy, and DLSS's image at the back buffer's size in the image's format (the game reads it in the
    // camera's place, or it is copied over a back buffer of that format). The DirectX 12 side of one replaced goes
    // once the queue has passed what may still read it.
    bool EnsureSceneTextures(uint32_t width, uint32_t height, DXGI_FORMAT format) noexcept
    {
        HRESULT hr = S_OK;
        if (!scene11_ || sceneWidth_ != width || sceneHeight_ != height || sceneFormat_ != format) {
            Opened old{scene12_, nullptr, 0};
            Retire(old);
            scene12_.Reset();
            scene11_.Reset();
            sceneWidth_ = sceneHeight_ = 0;
            hr = CreateShared(width, height, format, scene11_, scene12_);
            if (SUCCEEDED(hr)) {
                sceneWidth_ = width;
                sceneHeight_ = height;
                sceneFormat_ = format;
            }
        }
        if (SUCCEEDED(hr) && (!upscaled11_ || upscaledFormat_ != format)) {
            Opened old{upscaled12_, nullptr, 0};
            Retire(old);
            upscaled12_.Reset();
            upscaled11_.Reset();
            upscaledFormat_ = DXGI_FORMAT_UNKNOWN;
            hr = CreateShared(gameDesc_.Width, gameDesc_.Height, format, upscaled11_, upscaled12_);
            if (SUCCEEDED(hr)) upscaledFormat_ = format;
        }
        if (SUCCEEDED(hr)) return true;
        if (First(eSceneTextures))
            Log(L"the scene event's textures could not be made: 0x%08X (%ux%u format=%u, back buffer %ux%u format=%u)", unsigned(hr),
                width, height, unsigned(format), gameDesc_.Width, gameDesc_.Height, unsigned(twin_));
        return false;
    }
    // Before the back buffer's size or format changes: the upscaled texture had its size.
    void ReleaseSceneTextures() noexcept
    {
        Opened scene{scene12_, nullptr, 0}, upscaled{upscaled12_, nullptr, 0};
        Retire(scene);
        Retire(upscaled);
        scene12_.Reset();
        upscaled12_.Reset();
        scene11_.Reset();
        upscaled11_.Reset();
        sceneWidth_ = sceneHeight_ = 0;
        sceneFormat_ = upscaledFormat_ = DXGI_FORMAT_UNKNOWN;
    }

    // The presentation chain is what the copy needs: the size decided for it, the shared texture's format.
    bool InnerMatches() noexcept
    {
        DXGI_SWAP_CHAIN_DESC1 presented{};
        if (FAILED(inner_->GetDesc1(&presented))) return false;
        innerFormat_ = presented.Format;
        return presented.Width == outputWidth_ && presented.Height == outputHeight_ && presented.Format == presentFormat_;
    }

    // ---- the presentation chain's size
    // Request::outputAtWindow's rule for the game's buffers and the window as they are now: the client area when it
    // is at least the game's back buffer both ways and larger one way, otherwise the game's size.
    void WantedOutput(UINT& width, UINT& height) const noexcept
    {
        width = gameDesc_.Width;
        height = gameDesc_.Height;
        if (!outputAtWindow_) return;
        // A minimised window has no client area: the size the chain has stands in for it until the window is back.
        UINT clientWidth = outputWidth_, clientHeight = outputHeight_;
        if (!IsIconic(window_)) ClientSize(window_, clientWidth, clientHeight);
        if (clientWidth >= width && clientHeight >= height && (clientWidth > width || clientHeight > height)) {
            width = clientWidth;
            height = clientHeight;
        }
    }
    // Called with nothing of the bridge's still running: the stretch's pipeline may be replaced here. The chain is
    // only ever larger than the game's back buffer while the stretch exists to fill it.
    void DecideOutput() noexcept
    {
        PrepareStretch();
        UINT width = 0, height = 0;
        WantedOutput(width, height);
        outputWidth_ = width;
        outputHeight_ = height;
        scaled_ = width != gameDesc_.Width || height != gameDesc_.Height;
    }
    // " out=WxH" for a log line while the presentation chain is larger than the game's back buffer.
    void OutputText(wchar_t* text, size_t count) const noexcept
    {
        text[0] = L'\0';
        if (scaled_) _snwprintf_s(text, count, _TRUNCATE, L" out=%ux%u", outputWidth_, outputHeight_);
    }

    // ---- the stretch
    void ReleaseStretch() noexcept
    {
        stretchPipeline_.Reset();
        stretchFormat_ = DXGI_FORMAT_UNKNOWN;
        stretchEncode_ = false;
        stretchTargets_.Reset();
        stretchViews_.Reset();
        stretchRoot_.Reset();
    }
    // The stretch's objects, made once, and its pipeline for the shared texture's format (made again when a resize
    // changed that). On failure, report the step and its HRESULT.
    bool CreateStretch(const char*& why, HRESULT& hr) noexcept
    {
        const auto failed = [&](const char* step, HRESULT result) {
            why = step;
            hr = result;
            return false;
        };
        if (!stretchRoot_) {
            const HMODULE d3d12 = single_module::LoadSystemModule(L"d3d12.dll");
            using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
            const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
            if (!serialize) return failed("root_serializer_unavailable", E_NOINTERFACE);
            ComPtr<ID3DBlob> blob, messages;

            // A table with the image for the pixel shader, and its sampler. No input layout: the triangle comes
            // from the vertex index.
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 1;
            D3D12_ROOT_PARAMETER parameter{};
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameter.DescriptorTable = {1, &range};
            parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxAnisotropy = 1;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC rootDesc{};
            rootDesc.NumParameters = 1;
            rootDesc.pParameters = &parameter;
            rootDesc.NumStaticSamplers = 1;
            rootDesc.pStaticSamplers = &sampler;
            ComPtr<ID3D12RootSignature> root;
            HRESULT result = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages);
            if (SUCCEEDED(result) && !blob) result = E_FAIL;
            if (SUCCEEDED(result))
                result = device12_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
            if (FAILED(result) || !root) return failed("root_signature", result);

            // One view of each kind per list (Stretch).
            ComPtr<ID3D12DescriptorHeap> views, targets;
            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heapDesc.NumDescriptors = kLists;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            result = device12_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&views));
            if (FAILED(result) || !views) return failed("view_heap", result);
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            result = device12_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&targets));
            if (FAILED(result) || !targets) return failed("target_heap", result);

            stretchRoot_ = root;
            stretchViews_ = views;
            stretchTargets_ = targets;
            viewStep_ = device12_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            targetStep_ = device12_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        }
        if (stretchPipeline_ && stretchFormat_ == presentFormat_ && stretchEncode_ == hdr10_) return true;

        // Nothing is blended, culled or tested: every pixel of the target takes the value sampled for it (converted to
        // HDR10 while Request::hdr10 is in use).
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = stretchRoot_.Get();
        desc.VS = dxbc::StretchVS;
        desc.PS = hdr10_ ? dxbc::EncodePS : dxbc::StretchPS;
        D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
        blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
        blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        const D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
            D3D12_COMPARISON_FUNC_ALWAYS};
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.DepthStencilState.FrontFace = keep;
        desc.DepthStencilState.BackFace = keep;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = presentFormat_;
        desc.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT result = device12_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
        if (FAILED(result) || !pipeline) return failed("pipeline", result);
        stretchPipeline_ = pipeline;
        stretchFormat_ = presentFormat_;
        stretchEncode_ = hdr10_;
        return true;
    }
    // Request::hdr10 for the shared texture's format now: converting while it is FP16.
    void DecideFormat() noexcept
    {
        hdr10_ = hdr10Asked_ && twin_ == DXGI_FORMAT_R16G16B16A16_FLOAT;
        presentFormat_ = hdr10_ ? DXGI_FORMAT_R10G10B10A2_UNORM : twin_;
    }
    // Request::outputAtWindow and Request::hdr10 stand or fall with the stretch: when it cannot be made the
    // presentation chain has the game's size and format for the rest of this chain's life, as if neither had been
    // asked for.
    void PrepareStretch() noexcept
    {
        if (!outputAtWindow_ && !hdr10_) return;
        const char* step = "";
        HRESULT hr = S_OK;
        if (CreateStretch(step, hr)) return;
        const bool converting = hdr10_;
        outputAtWindow_ = false;
        hdr10Asked_ = hdr10_ = false;
        presentFormat_ = twin_;
        ReleaseStretch();
        if (First(eStretch))
            Log(L"the presentation chain keeps the game's %ls: the %ls could not be made, step=%hs result=0x%08X",
                converting ? L"size and format" : L"size", converting ? L"HDR10 conversion" : L"stretch to the window's size",
                step, unsigned(hr));
    }
    // While converting: the presentation chain's colour space is HDR10, set through the menu's layer (its interface is
    // drawn in that space too). False: the chain does not take it here (the display is not in HDR), and the caller
    // goes back to presenting FP16.
    bool SetInnerHdr10() noexcept
    {
        constexpr DXGI_COLOR_SPACE_TYPE kHdr10 = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        UINT support = 0;
        const HRESULT checked = inner3_->CheckColorSpaceSupport(kHdr10, &support);
        const HRESULT set = SUCCEEDED(checked) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)
            ? inner3_->SetColorSpace1(kHdr10) : E_FAIL;
        if (SUCCEEDED(set)) return true;
        if (First(eHdr10))
            Log(L"HDR10 is not taken by the presentation chain (check 0x%08X support 0x%X, set 0x%08X): FP16 is presented as FP16, "
                L"so DLSS-G generates no frames on this chain", unsigned(checked), support, unsigned(set));
        return false;
    }
    // The colour space the game set, on the presentation chain once it carries the game's format again.
    void PutGameSpace() noexcept
    {
        if (!gameSpaceSet_) return;
        UINT support = 0;
        if (SUCCEEDED(inner3_->CheckColorSpaceSupport(gameSpace_, &support)) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
            inner3_->SetColorSpace1(gameSpace_);
    }
    // After the presentation chain was made or resized: HDR10 while converting, and when that is refused the chain goes
    // back to the shared texture's format (the feed follows the resize as it follows any other).
    void SettleColour() noexcept
    {
        if (!hdr10_) {
            PutGameSpace();
            return;
        }
        if (SetInnerHdr10()) return;
        hdr10Asked_ = hdr10_ = false;
        presentFormat_ = twin_;
        if (scaled_ || outputAtWindow_) PrepareStretch();
        if (SUCCEEDED(inner_->ResizeBuffers(0, outputWidth_, outputHeight_, presentFormat_, innerFlags_))) {
            copyReady_ = copyReady_ && InnerMatches();
            PutGameSpace();
        } else copyReady_ = false;
    }
    // The shared colour drawn over the whole of `target`, which is in RENDER_TARGET here. Each list has views of
    // its own: the list that wrote them last has run (NextList), so nothing still reads them. The shared colour is
    // promoted from COMMON for the draw and decays back when its list ends, as a copy source does.
    void Stretch(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* target) noexcept
    {
        D3D12_CPU_DESCRIPTOR_HANDLE view = stretchViews_->GetCPUDescriptorHandleForHeapStart();
        view.ptr += static_cast<SIZE_T>(slot) * viewStep_;
        D3D12_GPU_DESCRIPTOR_HANDLE table = stretchViews_->GetGPUDescriptorHandleForHeapStart();
        table.ptr += static_cast<UINT64>(slot) * viewStep_;
        D3D12_CPU_DESCRIPTOR_HANDLE output = stretchTargets_->GetCPUDescriptorHandleForHeapStart();
        output.ptr += static_cast<SIZE_T>(slot) * targetStep_;
        D3D12_SHADER_RESOURCE_VIEW_DESC viewDesc{};
        viewDesc.Format = twin_;
        viewDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        viewDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        viewDesc.Texture2D.MipLevels = 1;
        device12_->CreateShaderResourceView(colour12_.Get(), &viewDesc, view);
        D3D12_RENDER_TARGET_VIEW_DESC outputDesc{};
        outputDesc.Format = presentFormat_;
        outputDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device12_->CreateRenderTargetView(target, &outputDesc, output);

        // The buffer's own size, whatever was asked of the chain: no part of it is left as it was.
        const D3D12_RESOURCE_DESC size = target->GetDesc();
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(size.Width), static_cast<float>(size.Height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(size.Width), static_cast<LONG>(size.Height)};
        ID3D12DescriptorHeap* const heaps[] = {stretchViews_.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(stretchRoot_.Get());
        list->SetGraphicsRootDescriptorTable(0, table);
        list->SetPipelineState(stretchPipeline_.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(1, &output, FALSE, nullptr);
        list->DrawInstanced(3, 1, 0, 0);
    }

    void Publish() noexcept
    {
        Summary summary;
        summary.valid = true;
        summary.width = gameDesc_.Width;
        summary.height = gameDesc_.Height;
        summary.outputWidth = outputWidth_;
        summary.outputHeight = outputHeight_;
        summary.gameFormat = uint32_t(gameDesc_.Format);
        summary.presentFormat = uint32_t(presentFormat_);
        summary.samples = gameDesc_.SampleDesc.Count;
        summary.swap = SwapName(gameDesc_.SwapEffect);
        summary.tearing = tearing_;
        summary.fullscreen = fullscreen_;
        SetSummary(summary);
    }

    // ---- a frame
    // What a present answers when the frame could not be carried across: a removed device's reason (the game then
    // makes its devices and its chain again), otherwise success for a frame that is not shown.
    HRESULT Lost() noexcept
    {
        HRESULT removed = device11_->GetDeviceRemovedReason();
        if (removed == S_OK) removed = device12_->GetDeviceRemovedReason();
        if (removed != S_OK && First(eRemoved)) Log(L"a device was removed: 0x%08X", unsigned(removed));
        return removed;
    }
    // The back buffer into the presentation chain's current buffer. False: nothing to present, `result` is the
    // present's answer.
    bool CopyAcross(HRESULT& result) noexcept
    {
        result = S_OK;
        if (!copyReady_) { result = Lost(); return false; }   // said when it was lost
        List* const entry = NextList();
        if (!entry) {
            if (First(eListBusy)) Log(L"frames are being left out: the bridge queue's earlier work did not finish within %u ms", unsigned(kListWaitMs));
            result = Lost();
            return false;
        }
        ID3D12GraphicsCommandList* const list = entry->list.Get();
        // From here every path closes the list.
        const auto abandon = [&](uint32_t reason, const wchar_t* step, HRESULT hr) {
            list->Close();
            if (First(reason)) Log(L"frames are being left out: %ls failed 0x%08X", step, unsigned(hr));
            result = Lost();
            return false;
        };

        // DirectX 11: the image into the texture both devices see, then the fence value the queue waits for.
        ComPtr<ID3D11Texture2D> back;
        HRESULT hr = hiddenChain_->GetBuffer(0, IID_PPV_ARGS(&back));
        if (FAILED(hr) || !back) return abandon(eBackBuffer, L"the hidden chain's GetBuffer", hr);
        if (observer_) live11::PresentedTexture(back.Get(),&capture_);
        {
            const Unpredicated unpredicated(context_.Get());
            if (gameDesc_.SampleDesc.Count <= 1) context_->CopyResource(colour11_.Get(), back.Get());
            else if (resolve11_) {
                context_->ResolveSubresource(resolve11_.Get(), 0, back.Get(), 0, gameDesc_.Format);
                context_->CopyResource(colour11_.Get(), resolve11_.Get());
            } else context_->ResolveSubresource(colour11_.Get(), 0, back.Get(), 0, twin_);
        }
        back.Reset();
        const uint64_t value = sharedValue_ + 1;
        hr = context4_->Signal(sharedFence11_.Get(), value);
        if (FAILED(hr)) return abandon(eSignal, L"the shared fence's signal on DirectX 11", hr);
        sharedValue_ = value;
        context_->Flush();
        hr = queue_->Wait(sharedFence12_.Get(), value);
        if (FAILED(hr)) return abandon(eQueueWait, L"the bridge queue's wait for the shared fence", hr);

        // DirectX 12: the presentation chain's buffer is fetched per frame and let go before the present.
        ComPtr<ID3D12Resource> target;
        hr = inner3_->GetBuffer(inner3_->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&target));
        if (FAILED(hr) || !target) return abandon(ePresentBuffer, L"the presentation chain's GetBuffer", hr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = target.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        const bool draw = scaled_ || hdr10_;
        barrier.Transition.StateAfter = draw ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COPY_DEST;
        list->ResourceBarrier(1, &barrier);
        // A larger presentation chain has the image drawn over the whole of its buffer, and so has one that converts it
        // to HDR10; one of the game's size and format takes it texel for texel.
        if (draw) Stretch(list, static_cast<uint32_t>(entry - lists_.data()), target.Get());
        else list->CopyResource(target.Get(), colour12_.Get());
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        hr = list->Close();
        if (FAILED(hr)) {
            if (First(eRecord)) Log(L"frames are being left out: the bridge's list could not be closed 0x%08X", unsigned(hr));
            result = Lost();
            return false;
        }
        ID3D12CommandList* const lists[] = {list};
        queue_->ExecuteCommandLists(1, lists);
        entry->done = Mark();
        return true;
    }
    ID3D12Resource* Open(Opened& slot, const live11::SharedTexture& shared, uint32_t reason, const wchar_t* name) noexcept
    {
        if (!shared.handle) { Retire(slot); return nullptr; }
        if (slot.handle == shared.handle && slot.generation == shared.generation) return slot.resource.Get();
        Retire(slot);
        slot.handle = shared.handle;
        slot.generation = shared.generation;
        const HRESULT hr = device12_->OpenSharedHandle(shared.handle, IID_PPV_ARGS(&slot.resource));
        if (FAILED(hr)) {
            slot.resource.Reset();
            if (First(reason))
                Log(L"the observer's %ls texture could not be opened on the DirectX 12 device: 0x%08X format=%u %ux%u", name,
                    unsigned(hr), unsigned(shared.format), shared.width, shared.height);
        }
        return slot.resource.Get();
    }
    // This frame's capture as resources of the bridge's device, ready before the presentation chain presents.
    void Translate() noexcept
    {
        scene_ = live::SceneCapture{};
        if (!captured_ && !capture_.beforeUi.handle) return;
        const live11::Capture& in = capture_;
        if (ID3D12Resource* const depth = Open(depth_, in.depth, eOpenDepth, L"depth")) {
            scene_.depth = depth;
            scene_.depthRead = DXGI_FORMAT_R32_FLOAT;
            scene_.depthWidth = in.depth.width;
            scene_.depthHeight = in.depth.height;
            scene_.depthFresh = in.depthFresh;
            scene_.reversedKnown = in.reversedKnown;
            scene_.reversed = in.reversed;
            scene_.depthKey = in.depthKey;
            scene_.depthDraws = in.depthDraws;
        }
        if (ID3D12Resource* const velocity = Open(velocity_, in.velocity, eOpenVelocity, L"velocity")) {
            scene_.velocity = velocity;
            scene_.velocityFormat = in.velocityFormat;
            scene_.velocityWidth = in.velocity.width;
            scene_.velocityHeight = in.velocity.height;
            scene_.velocityFresh = in.velocityFresh;
            scene_.velocityKey = in.velocityKey;
            scene_.velocityDraws = in.velocityDraws;
        }
        if (in.otherDepthKey) if (auto* image = Open(otherDepth_,in.otherDepth,eOpenDepth,L"alternative depth"))
            scene_.otherDepth = {image,in.otherDepthKey,in.otherDepth.width,in.otherDepth.height,in.otherDepth.format,in.otherReversed};
        if (in.otherVelocityKey) if (auto* image = Open(otherVelocity_,in.otherVelocity,eOpenVelocity,L"alternative velocity"))
            scene_.otherVelocity = {image,in.otherVelocityKey,in.otherVelocity.width,in.otherVelocity.height,in.otherVelocity.format};
        if (in.beforeUi.handle) {
            scene_.beforeUi = Open(beforeUi_,in.beforeUi,eOpenDepth,L"scene before the interface");
            scene_.beforeUiState = D3D12_RESOURCE_STATE_COMMON;
        }
        scene_.jitterX = in.jitterX;
        scene_.jitterY = in.jitterY;
        scene_.jittered = in.jittered;
        scene_.jitterMixed = in.jitterMixed;
        scene_.taaLeftOut = in.taaLeftOut;
        scene_.taaKept = in.taaKept;
        scene_.gameJitterX = in.gameJitterX;
        scene_.gameJitterY = in.gameJitterY;
        scene_.gameJitterPeriod = in.gameJitterPeriod;
        scene_.gameCameraKnown = in.cameraKnown;
        scene_.gameCameraStored = in.cameraKnown && in.cameraStored;
        if (in.cameraKnown) std::memcpy(scene_.gameCamera, in.camera, sizeof(scene_.gameCamera));
        scene_.depthTargets = in.depthTargets;
        scene_.velocityCandidates = in.velocityCandidates;
        // V1.8 game inputs: what the game handed XeSS on DirectX 11 (live11::OfferGameInput).
        scene_.gameInput = in.gameInput;
        scene_.gameScaleX = in.gameScaleX;
        scene_.gameScaleY = in.gameScaleY;
        scene_.jitterDeclared = in.jitterDeclared;
        scene_.gameReset = in.gameReset;
    }
    HRESULT PresentFrame(UINT sync, UINT flags) noexcept
    {
        const Call call(this);
        if (flags & DXGI_PRESENT_TEST) return S_OK;
        if (sync > 4 || tPresenting) return DXGI_ERROR_INVALID_CALL;
        // A present that shows no new frame has nothing to carry across.
        if (flags & DXGI_PRESENT_DO_NOT_SEQUENCE) return S_OK;

        CollectRetired();
        // Before the capture and the copy: a resize lets go of what the last present left behind.
        FollowWindow();
        capture_ = live11::Capture{};
        captured_ = observer_ && live11::CaptureFrame(capture_);
        HRESULT result = S_OK;
        if (CopyAcross(result)) {
            // Before the presentation chain's Present: the feed asks for the capture from inside it.
            Translate();
            // A blocking present is always a valid answer, so DO_NOT_WAIT is not passed on; the rest of the game's
            // flags describe its own chain. Tearing as the presentation chain was created for it.
            UINT presentFlags = flags & DXGI_PRESENT_RESTART;
            if (!sync && tearing_) presentFlags |= DXGI_PRESENT_ALLOW_TEARING;
            tPresenting = this;
            result = inner_->Present(sync, presentFlags);
            tPresenting = nullptr;
            if (hiddenPresent_) hiddenChain_->Present(0, 0);
        }
        if (observer_) live11::EndFrame();
        if (waitable_) ReleaseSemaphore(waitable_, 1, nullptr);
        return result;
    }

    // ---- resize
    HRESULT Resize(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) noexcept
    {
        const Call call(this);
        if (tPresenting == this) return DXGI_ERROR_INVALID_CALL;   // from inside the presentation chain's Present
        if (format != DXGI_FORMAT_UNKNOWN && !SupportedFormat(format)) {
            if (First(eResizeFormat)) Log(L"ResizeBuffers refused: the bridge does not carry format %u", unsigned(format));
            return DXGI_ERROR_INVALID_CALL;
        }
        // Zero is the game window's client size; the hidden chain would take its own window's.
        UINT clientWidth = 0, clientHeight = 0;
        if (!width || !height) ClientSize(window_, clientWidth, clientHeight);
        const UINT wantedWidth = width ? width : clientWidth, wantedHeight = height ? height : clientHeight;
        // A scene event's redirect still open (no present since) holds the back buffer, which ResizeBuffers refuses.
        if (observer_) live11::CloseRedirect();
        // Check before either chain changes. A busy queue leaves the old pair intact.
        if (!Drain()) {
            const HRESULT lost = Lost();
            return FAILED(lost) ? lost : DXGI_ERROR_WAS_STILL_DRAWING;
        }
        const HRESULT hr = hiddenChain_->ResizeBuffers(count, wantedWidth, wantedHeight, format, flags & ~kHiddenDropped);
        // As a real chain answers: a game that still holds its buffers is told so.
        if (FAILED(hr)) return hr;

        const DXGI_SWAP_CHAIN_DESC1 before = gameDesc_;
        DXGI_SWAP_CHAIN_DESC1 now{};
        if (SUCCEEDED(hiddenChain_->GetDesc1(&now))) {
            gameDesc_.Width = now.Width;
            gameDesc_.Height = now.Height;
            gameDesc_.Format = now.Format;
            gameDesc_.BufferCount = now.BufferCount;
        } else {
            gameDesc_.Width = wantedWidth;
            gameDesc_.Height = wantedHeight;
            if (format != DXGI_FORMAT_UNKNOWN) gameDesc_.Format = format;
            if (count) gameDesc_.BufferCount = count;
        }
        gameDesc_.Flags = flags;
        sourceWidth_ = sourceHeight_ = 0;
        const DXGI_FORMAT twin = UnormTwin(gameDesc_.Format);
        // A game that resizes to what it has (every WM_SIZE of a drag) keeps the shared texture, and the
        // presentation chain as it is too unless the window now asks another size of it (Request::outputAtWindow).
        const bool kept = copyReady_ && gameDesc_.Width == before.Width && gameDesc_.Height == before.Height && twin == twin_
            && (gameDesc_.Format == before.Format || gameDesc_.SampleDesc.Count <= 1);
        UINT outputWidth = 0, outputHeight = 0;
        WantedOutput(outputWidth, outputHeight);
        if (kept && outputWidth == outputWidth_ && outputHeight == outputHeight_) {
            Publish();
            return S_OK;
        }
        return Rebuild(!kept, twin, flags, L"resized", true);
    }
    // The presentation chain made to fit again, for both ways its size changes: the game resized its buffers
    // (`game`: the shared texture and the observer follow them) or only the window changed. Everything of the old
    // size goes once the queue is done with it. The presentation chain's own layer tells the feed about its resize.
    HRESULT Rebuild(bool game, DXGI_FORMAT twin, UINT flags, const wchar_t* cause, bool drained = false) noexcept
    {
        if (!drained && !Drain()) return DXGI_ERROR_WAS_STILL_DRAWING;
        if (game) ReleaseSceneTextures();
        scene_ = live::SceneCapture{};
        captured_ = false;
        depth_ = Opened{};
        velocity_ = otherDepth_ = otherVelocity_ = beforeUi_ = Opened{};
        retired_.clear();
        twin_ = twin;
        DecideFormat();
        const HRESULT colour = game ? CreateColour() : S_OK;
        DecideOutput();
        const HRESULT presented = inner_->ResizeBuffers(0, outputWidth_, outputHeight_,
            presentFormat_ == innerFormat_ ? DXGI_FORMAT_UNKNOWN : presentFormat_, innerFlags_);
        if (game && observer_) live11::Resized(gameDesc_.Width, gameDesc_.Height);
        bool matches = SUCCEEDED(presented) && InnerMatches();
        copyReady_ = SUCCEEDED(colour) && matches;
        if (SUCCEEDED(presented)) {
            SettleColour();
            matches = matches && InnerMatches();
        }
        Publish();
        wchar_t output[32];
        OutputText(output, std::size(output));
        Log(L"%ls: game %ux%u%ls format=%u buffers=%u flags=0x%X -> shared colour %ux%u, presentation chain %ux%u format=%u hdr10=%d (%ls)",
            cause, gameDesc_.Width, gameDesc_.Height, output, unsigned(gameDesc_.Format), gameDesc_.BufferCount, flags,
            gameDesc_.Width, gameDesc_.Height, outputWidth_, outputHeight_, unsigned(presentFormat_), hdr10_,
            copyReady_ ? L"ready" : L"NOT ready: frames are left out");
        if (FAILED(presented)) {
            if (First(eResizeInner)) Log(L"the presentation chain's ResizeBuffers failed 0x%08X", unsigned(presented));
            return presented;
        }
        if (FAILED(colour)) {
            if (First(eResizeColour)) Log(L"the shared colour texture could not be made again 0x%08X", unsigned(colour));
            return colour;
        }
        if (!matches && First(eMismatch)) Log(L"the presentation chain did not take the size or format asked of it");
        return S_OK;
    }
    // The window's client area changed without a ResizeBuffers of the game's (a border dragged, a window the game
    // or the fullscreen emulation made borderless): the presentation chain follows before this frame is copied.
    void FollowWindow() noexcept
    {
        if (!outputAtWindow_) return;
        const ULONGLONG now = GetTickCount64();
        if (now - windowChecked_ < kWindowCheckMs) return;
        windowChecked_ = now;
        UINT width = 0, height = 0;
        WantedOutput(width, height);
        if (width == outputWidth_ && height == outputHeight_) return;
        // A chain that is not ready has its shared texture made again too, as a resize of the game's would.
        Rebuild(!copyReady_, twin_, gameDesc_.Flags, L"followed the window");
    }

    // ---- the game's window
    HRESULT ContainingOutput(IDXGIOutput** output) noexcept
    {
        *output = nullptr;
        const HMONITOR monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
        for (UINT index = 0; adapter_ && index < 64; ++index) {
            ComPtr<IDXGIOutput> candidate;
            DXGI_OUTPUT_DESC desc{};
            if (adapter_->EnumOutputs(index, &candidate) != S_OK || !candidate) break;
            if (SUCCEEDED(candidate->GetDesc(&desc)) && desc.Monitor == monitor) {
                *output = candidate.Detach();
                return S_OK;
            }
        }
        // An adapter that drives no display of its own (a laptop's discrete GPU): the hidden chain's answer.
        return hiddenChain_->GetContainingOutput(output);
    }
    // Under the lock. The frame bits taken off are the ones put back, whatever else the game changed meanwhile.
    WindowChange DecideFullscreen(bool fullscreen, IDXGIOutput* target) noexcept
    {
        WindowChange change;
        if (fullscreen == fullscreen_) return change;
        change.switched = true;
        change.fullscreen = fullscreen;
        if (fullscreen) {
            DXGI_OUTPUT_DESC output{};
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            bool cover = false;
            if (target && SUCCEEDED(target->GetDesc(&output))) { change.rect = output.DesktopCoordinates; cover = true; }
            else if (GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &monitor)) { change.rect = monitor.rcMonitor; cover = true; }
            savedStyle_ = GetWindowLongPtrW(window_, GWL_STYLE) & kFrameStyle;
            savedExStyle_ = GetWindowLongPtrW(window_, GWL_EXSTYLE) & kFrameExStyle;
            saved_ = cover && GetWindowRect(window_, &savedRect_);
            if (saved_) {
                change.apply = true;
                change.styleClear = kFrameStyle;
                change.exStyleClear = kFrameExStyle;
            }
        } else if (saved_) {
            saved_ = false;
            change.apply = true;
            change.styleSet = savedStyle_;
            change.exStyleSet = savedExStyle_;
            change.rect = savedRect_;
        }
        fullscreen_ = fullscreen;
        Publish();
        return change;
    }
    void ApplyWindow(const WindowChange& change) noexcept
    {
        if (!change.switched) return;
        if (change.apply) {
            SetWindowLongPtrW(window_, GWL_STYLE, (GetWindowLongPtrW(window_, GWL_STYLE) & ~change.styleClear) | change.styleSet);
            SetWindowLongPtrW(window_, GWL_EXSTYLE, (GetWindowLongPtrW(window_, GWL_EXSTYLE) & ~change.exStyleClear) | change.exStyleSet);
            SetWindowPos(window_, nullptr, change.rect.left, change.rect.top, change.rect.right - change.rect.left,
                change.rect.bottom - change.rect.top, SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        Log(L"fullscreen %ls: the game's window %ls (%ld,%ld)-(%ld,%ld); neither real chain leaves windowed mode",
            change.fullscreen ? L"asked" : L"left",
            !change.apply ? L"stays as it is" : change.fullscreen ? L"is borderless over its monitor" : L"has its frame and place back",
            change.rect.left, change.rect.top, change.rect.right, change.rect.bottom);
    }

    std::atomic<ULONG> refs_{1};
    CRITICAL_SECTION lock_;
    HRESULT failure_ = S_OK;

    // The game's side.
    HWND window_ = nullptr;
    Seat seat_ = Seat::eNone;
    ComPtr<IDXGIFactory2> factory_;
    ComPtr<IDXGIAdapter> adapter_;
    ComPtr<ID3D11Device> device11_;
    ComPtr<ID3D11Device5> device11_5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    DXGI_SWAP_CHAIN_DESC1 gameDesc_{};                    // as the game sees its chain
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc_{};
    DXGI_RGBA background_{0.0f, 0.0f, 0.0f, 1.0f};
    UINT sourceWidth_ = 0, sourceHeight_ = 0;
    bool waitableAsked_ = false;
    UINT maxLatency_ = 1;
    HANDLE waitable_ = nullptr;

    // Emulated fullscreen.
    bool fullscreen_ = false, saved_ = false;
    LONG_PTR savedStyle_ = 0, savedExStyle_ = 0;
    RECT savedRect_{};

    // The DirectX 11 chain the game renders into.
    HWND hidden_ = nullptr;
    ComPtr<IDXGISwapChain1> hiddenChain_;
    ComPtr<IDXGISwapChain3> hiddenChain3_;
    bool hiddenPresent_ = false;

    // The DirectX 12 side.
    ComPtr<ID3D12Device> device12_, wrappedDevice_;          // the native device, and as created (ReShade's wrapper)
    ComPtr<ID3D12CommandQueue> queue_, wrappedQueue_;
    bool published_ = false;
    ComPtr<ID3D12Fence> sharedFence12_;
    ComPtr<ID3D11Fence> sharedFence11_;
    uint64_t sharedValue_ = 0;                            // signalled on DirectX 11; starts at 1, only rises
    ComPtr<ID3D12Fence> ownFence_;
    uint64_t ownValue_ = 0;
    bool signalPending_ = false;
    HANDLE ownEvent_ = nullptr;
    std::array<List, kLists> lists_{};
    uint32_t nextList_ = 0;

    // The image's way across.
    DXGI_FORMAT twin_ = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> colour11_, resolve11_;
    ComPtr<ID3D12Resource> colour12_;
    bool copyReady_ = false;

    // The presentation chain: the menu's proxy over the seat's chain, on the game's window.
    ComPtr<IDXGISwapChain1> inner_;
    ComPtr<IDXGISwapChain3> inner3_;
    ComPtr<IDXGISwapChain4> inner4_;
    DXGI_FORMAT innerFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT innerFlags_ = 0;
    bool tearing_ = false;
    // Its size: the game's, or the window's client area (Request::outputAtWindow).
    bool outputAtWindow_ = false;                         // asked for, and not given up for want of the stretch
    UINT outputWidth_ = 0, outputHeight_ = 0;
    bool scaled_ = false;                                 // larger than the game's back buffer: the copy is a stretch
    ULONGLONG windowChecked_ = 0;                         // GetTickCount64 when a present last looked at the window

    // Request::hdr10: asked for; in use (the game's buffer is FP16 and the conversion stands); the presentation chain's
    // format (presentFormat_: R10G10B10A2 while converting, else the shared texture's); and the colour space the game
    // last set on its chain (kept on the hidden chain while converting, put on the presentation chain otherwise).
    bool hdr10Asked_ = false, hdr10_ = false;
    DXGI_FORMAT presentFormat_ = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE gameSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool gameSpaceSet_ = false;

    // The stretch, made when the window's size was asked for or to convert (Request::hdr10).
    ComPtr<ID3D12RootSignature> stretchRoot_;
    ComPtr<ID3D12PipelineState> stretchPipeline_;
    DXGI_FORMAT stretchFormat_ = DXGI_FORMAT_UNKNOWN;     // what stretchPipeline_ renders to
    bool stretchEncode_ = false;                          // stretchPipeline_ converts (EncodePS)
    ComPtr<ID3D12DescriptorHeap> stretchViews_, stretchTargets_;
    UINT viewStep_ = 0, targetStep_ = 0;

    // The scene event's textures, both made on DirectX 11 and opened on DirectX 12: the camera's image at its own size
    // (DLSS's input), and DLSS's image at the back buffer's size (copied over the back buffer).
    ComPtr<ID3D11Texture2D> scene11_, upscaled11_;
    ComPtr<ID3D12Resource> scene12_, upscaled12_;
    uint32_t sceneWidth_ = 0, sceneHeight_ = 0;
    DXGI_FORMAT sceneFormat_ = DXGI_FORMAT_UNKNOWN, upscaledFormat_ = DXGI_FORMAT_UNKNOWN;

    // The observer and its textures.
    bool observer_ = false, captured_ = false;
    live11::Capture capture_{};
    live::SceneCapture scene_{};
    Opened depth_, velocity_, otherDepth_, otherVelocity_, beforeUi_;
    std::vector<Retired> retired_;
};

bool Chain::Init(const Request& request, const char*& why)
{
    const auto failed = [&](const char* step, HRESULT hr) {
        why = step;
        failure_ = hr;
        return false;
    };
    window_ = request.window;
    factory_ = request.factory;
    device11_ = request.device;
    seat_ = request.seat;
    outputAtWindow_ = request.outputAtWindow;
    gameDesc_ = request.desc;
    if (request.fullscreenGiven) fullscreenDesc_ = request.fullscreen;
    else fullscreenDesc_.Windowed = TRUE;

    // a. What the bridge does not carry stays a DirectX 11 chain of the game's own.
    if (gameDesc_.Stereo || (gameDesc_.BufferUsage & ~kGameUsage)) return failed("usage", E_INVALIDARG);
    if (!SupportedFormat(gameDesc_.Format)) return failed("format", E_INVALIDARG);
    device11_->GetImmediateContext(&context_);
    if (FAILED(device11_.As(&device11_5_)) || !context_ || FAILED(context_.As(&context4_))) return failed("no_fence_support", E_NOINTERFACE);
    if (!gameDesc_.Width || !gameDesc_.Height) {
        UINT clientWidth = 0, clientHeight = 0;
        ClientSize(window_, clientWidth, clientHeight);
        if (!gameDesc_.Width) gameDesc_.Width = clientWidth;
        if (!gameDesc_.Height) gameDesc_.Height = clientHeight;
    }
    twin_ = UnormTwin(gameDesc_.Format);
    hdr10Asked_ = request.hdr10;
    DecideFormat();

    // b. A DirectX 12 device on the game's adapter, and the queue the presentation chain presents from.
    ComPtr<IDXGIDevice> dxgiDevice;
    DXGI_ADAPTER_DESC adapterDesc{};
    HRESULT hr = device11_.As(&dxgiDevice);
    if (SUCCEEDED(hr)) hr = dxgiDevice->GetAdapter(&adapter_);
    if (SUCCEEDED(hr) && adapter_) hr = adapter_->GetDesc(&adapterDesc);
    if (FAILED(hr) || !adapter_) return failed("adapter", hr);
    const bool dlssg = seat_ == Seat::eDlssg;
    if (dlssg && seat_dlssg::Started()) {
        // One Streamline per process: a later chain presents from the device it was started on.
        device12_ = seat_dlssg::Device();
        wrappedDevice_ = gWrappedDevice;
        if (!device12_) return failed("d3d12_device", E_FAIL);
    } else {
        // System32's D3D12CreateDevice, resolved at run time (no d3d12 import).
        const HMODULE d3d12 = single_module::LoadSystemModule(L"d3d12.dll");
        const auto create = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
        {
            // MFG Unlock: ReShade hooks that export, so this device may be its wrapper. The bridge works on the native
            // one; the wrapper makes the queue the presentation chain is created on, so ReShade attaches to that chain.
            const single_overlay::InternalScope internal;
            hr = create ? create(adapter_.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&wrappedDevice_)) : E_NOINTERFACE;
        }
        if (FAILED(hr) || !wrappedDevice_) return failed("d3d12_device", hr);
        if (!single_overlay::native::Unwrap(wrappedDevice_.Get(), device12_) || !device12_) return failed("d3d12_device_native", E_FAIL);
    }
    if (!SameLuid(device12_->GetAdapterLuid(), adapterDesc.AdapterLuid)) return failed("adapter", E_FAIL);
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (dlssg) {
        if (!seat_dlssg::Started()) {
            const char* step = "";
            if (!seat_dlssg::Start(device12_.Get(), false, step)) return failed(step && step[0] ? step : "seat_start", E_FAIL);
            // Streamline is never shut down, so the device it was started on stays for the process, whatever
            // becomes of this chain.
            device12_->AddRef();
            gWrappedDevice = wrappedDevice_.Get();
            wrappedDevice_->AddRef();
        }
    }
    {
        const single_overlay::InternalScope internal;
        hr = (wrappedDevice_ ? wrappedDevice_.Get() : device12_.Get())->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&wrappedQueue_));
    }
    if (SUCCEEDED(hr) && (!wrappedQueue_ || !single_overlay::native::Unwrap(wrappedQueue_.Get(), queue_))) hr = E_FAIL;
    if (FAILED(hr) || !queue_) return failed("queue", hr);

    // c. The fence both devices see (DirectX 11 signals it, the queue waits for it), and the queue's own.
    HANDLE handle = nullptr;
    hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&sharedFence12_));
    if (SUCCEEDED(hr)) hr = device12_->CreateSharedHandle(sharedFence12_.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
    if (SUCCEEDED(hr)) hr = device11_5_->OpenSharedFence(handle, IID_PPV_ARGS(&sharedFence11_));
    if (handle) CloseHandle(handle);
    if (FAILED(hr) || !sharedFence11_) return failed("shared_fence", hr);
    hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ownFence_));
    for (List& entry : lists_) {
        if (SUCCEEDED(hr)) hr = device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&entry.allocator));
        if (SUCCEEDED(hr))
            hr = device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, entry.allocator.Get(), nullptr, IID_PPV_ARGS(&entry.list));
        if (SUCCEEDED(hr)) hr = entry.list->Close();
    }
    if (SUCCEEDED(hr)) {
        ownEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ownEvent_) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (FAILED(hr)) return failed("command_objects", hr);

    // d. The game's description as a real DirectX 11 chain on a window nobody sees: its buffer 0 is the game's back
    //    buffer, so views, multisampling and every GetBuffer and ResizeBuffers rule are the real ones.
    hidden_ = CreateHiddenWindow(gameDesc_.Width, gameDesc_.Height);
    if (!hidden_) return failed("hidden_window", HRESULT_FROM_WIN32(GetLastError()));
    DXGI_SWAP_CHAIN_DESC1 hiddenDesc = gameDesc_;
    hiddenDesc.Flags &= ~kHiddenDropped;
    hr = live_host::CreateHiddenChain(factory_.Get(), device11_.Get(), hidden_, hiddenDesc, &hiddenChain_);
    if (FAILED(hr) || !hiddenChain_) return failed("hidden_chain", hr);
    hiddenChain_.As(&hiddenChain3_);
    DXGI_SWAP_CHAIN_DESC1 made{};
    if (SUCCEEDED(hiddenChain_->GetDesc1(&made))) gameDesc_.BufferCount = made.BufferCount;
    hiddenPresent_ = HiddenPresentAsked();
    waitableAsked_ = (gameDesc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
    if (waitableAsked_) waitable_ = CreateSemaphoreW(nullptr, LONG(maxLatency_), DXGI_MAX_SWAP_CHAIN_BUFFERS, nullptr);

    // e. The texture the image crosses in.
    hr = CreateColour();
    if (FAILED(hr)) return failed("shared_colour", hr);

    // f. The presentation chain on the game's window, through the menu's DXGI layer: the seat takes it and the feed
    //    attaches from inside this call, so what the feed asks the bridge for is there first. Its size is the game's,
    //    or the window's when that was asked for and the stretch that fills a larger chain could be made.
    BOOL tearing = FALSE;
    ComPtr<IDXGIFactory5> factory5;
    tearing_ = SUCCEEDED(factory_.As(&factory5)) && factory5
        && SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing;
    innerFlags_ = tearing_ ? UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u;
    DecideOutput();
    DXGI_SWAP_CHAIN_DESC1 presentDesc{};
    presentDesc.Width = outputWidth_;
    presentDesc.Height = outputHeight_;
    presentDesc.Format = presentFormat_;
    presentDesc.SampleDesc.Count = 1;
    presentDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    presentDesc.BufferCount = kPresentBuffers;
    presentDesc.Scaling = DXGI_SCALING_STRETCH;
    presentDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    presentDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    presentDesc.Flags = innerFlags_;
    gDevice.store(device12_.Get(), std::memory_order_release);
    gQueue.store(queue_.Get(), std::memory_order_release);
    gActive.store(true, std::memory_order_release);
    published_ = true;
    hr = live_host::CreatePresentChain(factory_.Get(), wrappedQueue_.Get(), window_, presentDesc, nullptr, &inner_);
    if (FAILED(hr) || !inner_) return failed("present_chain", hr);
    hr = inner_.As(&inner3_);
    if (FAILED(hr) || !inner3_) return failed("present_chain3", hr);
    inner_.As(&inner4_);
    if (!InnerMatches()) return failed("present_chain_desc", E_FAIL);
    copyReady_ = true;
    SettleColour();
    // Alt+Enter would take the presentation chain into a real fullscreen state behind the game's back, and a flip
    // chain does not present again until it is resized for it.
    factory_->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER);

    // g. The observer. Without it frames still present; there is nothing to feed.
    observer_ = live11::Attach(device11_.Get(), context_.Get(), gameDesc_.Width, gameDesc_.Height);
    // Unreal's anti-aliasing pass comes here for DLSS to take its place (alpha.29, TaaEvent).
    if (observer_) live11::SetTaaHandler(&OnTaaPass);

    // h.
    Publish();
    AcquireSRWLockExclusive(&gLiveLock);
    gLive = this;
    ReleaseSRWLockExclusive(&gLiveLock);
    wchar_t output[32];
    OutputText(output, std::size(output));
    Log(L"created: game %ux%u%ls format=%u samples=%u buffers=%u swap=%hs usage=0x%X flags=0x%X fullscreen=%d | hidden chain "
        L"flags=0x%X present=%d | shared colour format=%u | presentation chain %ux%u format=%u hdr10=%d buffers=%u swap=flip_discard "
        L"tearing=%d | seat=%hs observer=%d wait=fence adapter=%.100ls",
        gameDesc_.Width, gameDesc_.Height, output, unsigned(gameDesc_.Format), gameDesc_.SampleDesc.Count, gameDesc_.BufferCount,
        SwapName(gameDesc_.SwapEffect), unsigned(gameDesc_.BufferUsage), gameDesc_.Flags,
        request.fullscreenGiven && !request.fullscreen.Windowed, hiddenDesc.Flags, hiddenPresent_, unsigned(twin_),
        outputWidth_, outputHeight_, unsigned(innerFormat_), hdr10_, kPresentBuffers, tearing_, live_policy::SeatName(seat_),
        observer_, adapterDesc.Description);
    return true;
}

// The last reference went (or Init stopped part-way): everything that exists is undone, in the order that leaves
// nothing in use by what is released after it.
Chain::~Chain()
{
    // No scene event finds this chain from here on; one under way holds a reference, so it is not running now.
    AcquireSRWLockExclusive(&gLiveLock);
    if (gLive == this) gLive = nullptr;
    ReleaseSRWLockExclusive(&gLiveLock);
    if (observer_) live11::Detach();
    // Only on teardown of a lost D3D11 device can its fence never advance. Never
    // manufacture completion on behalf of a live producer during a resize.
    if (sharedFence12_ && sharedValue_ && device11_ && FAILED(device11_->GetDeviceRemovedReason()))
        sharedFence12_->Signal(sharedValue_);
    std::array<ComPtr<ID3D12Resource>, kPresentBuffers> held{};
    if (!Drain() && inner_ && device12_ && SUCCEEDED(device12_->GetDeviceRemovedReason())) {
        // Keep the outstanding copy destinations while releasing the proxy so it can detach the feed.
        for (UINT i = 0; i < kPresentBuffers; ++i) inner_->GetBuffer(i, IID_PPV_ARGS(&held[i]));
    }
    scene_ = live::SceneCapture{};
    // The presentation chain: the menu's layer detaches the feed here, which may still ask for the bridge's queue.
    inner4_.Reset();
    inner3_.Reset();
    inner_.Reset();
    if (!Drain() && device12_ && SUCCEEDED(device12_->GetDeviceRemovedReason())) {
        Log(L"bridge GPU work still outstanding on release, keeping queued resources");
        for (auto& buffer : held) (void)buffer.Detach();
        for (auto& retired : retired_) (void)retired.resource.Detach();
        for (auto& entry : lists_) {
            (void)entry.list.Detach();
            (void)entry.allocator.Detach();
        }
        (void)depth_.resource.Detach();
        (void)velocity_.resource.Detach();
        (void)beforeUi_.resource.Detach();
        (void)otherDepth_.resource.Detach();
        (void)otherVelocity_.resource.Detach();
        (void)colour12_.Detach();
        (void)scene12_.Detach();
        (void)upscaled12_.Detach();
        (void)stretchRoot_.Detach();
        (void)stretchPipeline_.Detach();
        (void)stretchViews_.Detach();
        (void)stretchTargets_.Detach();
        (void)ownFence_.Detach();
        (void)sharedFence12_.Detach();
        (void)queue_.Detach();
        ownEvent_ = nullptr;
    }
    if (published_) {
        gQueue.store(nullptr, std::memory_order_release);
        gDevice.store(nullptr, std::memory_order_release);
    }
    // The DirectX 12 objects.
    retired_.clear();
    depth_ = Opened{};
    velocity_ = otherDepth_ = otherVelocity_ = beforeUi_ = Opened{};
    colour12_.Reset();
    scene12_.Reset();
    upscaled12_.Reset();
    ReleaseStretch();
    for (List& entry : lists_) {
        entry.list.Reset();
        entry.allocator.Reset();
    }
    ownFence_.Reset();
    sharedFence12_.Reset();
    queue_.Reset();
    wrappedQueue_.Reset();
    device12_.Reset();
    wrappedDevice_.Reset();
    if (ownEvent_) CloseHandle(ownEvent_);
    // The DirectX 11 side: what was shared, then the hidden chain and its window. A window is destroyed by the
    // thread that made it; from another thread it is asked to close itself.
    sharedFence11_.Reset();
    colour11_.Reset();
    resolve11_.Reset();
    scene11_.Reset();
    upscaled11_.Reset();
    hiddenChain3_.Reset();
    hiddenChain_.Reset();
    if (hidden_ && !DestroyWindow(hidden_)) PostMessageW(hidden_, WM_CLOSE, 0, 0);
    if (waitable_) CloseHandle(waitable_);
    context4_.Reset();
    context_.Reset();
    device11_5_.Reset();
    device11_.Reset();
    adapter_.Reset();
    factory_.Reset();
    if (published_) {
        SetSummary(Summary{});
        gActive.store(false, std::memory_order_release);
    }
    DeleteCriticalSection(&lock_);
    gClaimed.store(false, std::memory_order_release);
}

// On the game's render thread, in the middle of its frame (live_bridge.h SceneEvent).
void Chain::SceneEvent() noexcept
{
    const Call call(this);
    if (tPresenting || tScene) return;
    gSceneEvents.fetch_add(1, std::memory_order_relaxed);
    LARGE_INTEGER began{};
    QueryPerformanceCounter(&began);
    const auto skip = [](const char* why) { gSceneWhy.store(why, std::memory_order_relaxed); };
    if (!copyReady_ || !observer_) return skip("not_ready");
    if (seat_ != Seat::eDlssg) return skip("seat");
    if (gameDesc_.SampleDesc.Count > 1) return skip("msaa_back_buffer");
    const SceneHandler handler = gSceneHandler.load(std::memory_order_acquire);
    if (!handler) return skip("no_feed");

    // Where the camera finished: the back buffer itself, or a texture of the window's shape no larger than it.
    live11::ColourTarget camera;
    if (!live11::LastColourTarget(camera)) return skip("no_colour_target");
    ComPtr<ID3D11Texture2D> source;
    source.Attach(camera.texture);
    ComPtr<ID3D11Texture2D> back;
    HRESULT hr = hiddenChain_->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr) || !back) return skip("back_buffer");
    const bool inPlace = source.Get() == back.Get();
    gSceneWidth.store(camera.width, std::memory_order_relaxed);
    gSceneHeight.store(camera.height, std::memory_order_relaxed);
    if (!inPlace) {
        if (camera.width > gameDesc_.Width || camera.height > gameDesc_.Height) return skip("larger_than_back_buffer");
        const double shaped = double(camera.width) * double(gameDesc_.Height) / double(gameDesc_.Width);
        if (std::fabs(shaped - double(camera.height)) > 1.5) return skip("not_the_window_shape");
    }
    const DXGI_FORMAT format = inPlace ? twin_ : UnormTwin(camera.viewFormat);
    if (!SupportedFormat(format)) return skip("format");
    if (!EnsureSceneTextures(camera.width, camera.height, format)) return skip("textures");

    // DirectX 11: the frame's depth and vectors finished, the camera's image across, the fence the queue waits for.
    capture_ = live11::Capture{};
    captured_ = live11::CaptureFrame(capture_);
    {
        const Unpredicated unpredicated(context_.Get());
        context_->CopySubresourceRegion(scene11_.Get(), 0, 0, 0, 0, source.Get(), 0, nullptr);
    }
    uint64_t value = sharedValue_ + 1;
    hr = context4_->Signal(sharedFence11_.Get(), value);
    if (FAILED(hr)) {
        if (First(eSceneSync)) Log(L"scene event: the shared fence's signal on DirectX 11 failed 0x%08X", unsigned(hr));
        return skip("signal");
    }
    sharedValue_ = value;
    context_->Flush();
    hr = queue_->Wait(sharedFence12_.Get(), value);
    if (FAILED(hr)) return skip("queue_wait");
    Translate();

    // The feed: composition and DLSS on the bridge queue.
    live::SceneColor scene{};
    scene.texture = scene12_.Get();
    scene.state = D3D12_RESOURCE_STATE_COMMON;
    scene.width = camera.width;
    scene.height = camera.height;
    scene.format = format;
    // A camera image that is not the back buffer is a render texture, which Unity stores upside down on Direct3D.
    scene.upsideDown = !inPlace;
    LARGE_INTEGER fed{}, done{};
    QueryPerformanceCounter(&fed);
    tScene = this;
    const bool shown = handler(scene, upscaled12_.Get());
    tScene = nullptr;
    QueryPerformanceCounter(&done);
    if (!shown) return skip("dlss_not_run");
    const SceneTime time(began.QuadPart, done.QuadPart - fed.QuadPart);

    // DirectX 12 wrote DLSS's image: the game's context waits for it on the GPU and copies it over the back buffer.
    value = sharedValue_ + 1;
    hr = queue_->Signal(sharedFence12_.Get(), value);
    if (FAILED(hr)) return skip("queue_signal");
    sharedValue_ = value;
    hr = context4_->Wait(sharedFence11_.Get(), value);
    if (FAILED(hr)) {
        if (First(eSceneSync)) Log(L"scene event: DirectX 11's wait for the queue failed 0x%08X", unsigned(hr));
        return skip("context_wait");
    }
    gSceneShown.fetch_add(1, std::memory_order_relaxed);
    // The back buffer itself: DLSS's image goes over it, and the game draws its interface on top.
    if (inPlace) {
        const Unpredicated unpredicated(context_.Get());
        context_->CopyResource(back.Get(), upscaled11_.Get());
        return skip("in_place");
    }
    // A render texture: the game reads DLSS's image in its place, and its interface goes to the back buffer's size.
    skip(live11::OpenRedirect(source.Get(), upscaled11_.Get(), back.Get()) ? "upscaled" : "upscaled_no_redirect");
}

// On the game's render thread right after Unreal's anti-aliasing pass ran (live_d3d11.h TaaPass, alpha.29): the scene
// event's work, with the part of the pass's picture the scene fills as the scene and the pass's output as where DLSS's
// image goes. Everything the game draws after the pass then reads DLSS's image. True: it is in the output.
bool Chain::TaaEvent(const live11::TaaPass& pass) noexcept
{
    const Call call(this);
    if (tPresenting || tScene || !pass.picture || !pass.output) return false;
    gSceneEvents.fetch_add(1, std::memory_order_relaxed);
    LARGE_INTEGER began{};
    QueryPerformanceCounter(&began);
    const auto skip = [](const char* why) {
        gSceneWhy.store(why, std::memory_order_relaxed);
        return false;
    };
    if (!copyReady_ || !observer_) return skip("not_ready");
    if (seat_ != Seat::eDlssg) return skip("seat");
    const SceneHandler handler = gSceneHandler.load(std::memory_order_acquire);
    if (!handler) return skip("no_feed");
    // DLSS's image is made at the back buffer's size: the pass's output must have it.
    if (pass.outputWidth != gameDesc_.Width || pass.outputHeight != gameDesc_.Height) return skip("taa_output_size");
    if (!pass.width || !pass.height || pass.width > pass.outputWidth || pass.height > pass.outputHeight) return skip("taa_part");
    D3D11_TEXTURE2D_DESC input{};
    pass.picture->GetDesc(&input);
    if (input.SampleDesc.Count != 1 || pass.width > input.Width || pass.height > input.Height
        || pass.x > input.Width - pass.width || pass.y > input.Height - pass.height) return skip("taa_bounds");
    if (!SupportedFormat(pass.format)) return skip("taa_format");
    if (!EnsureSceneTextures(pass.width, pass.height, pass.format)) return skip("textures");
    gSceneWidth.store(pass.width, std::memory_order_relaxed);
    gSceneHeight.store(pass.height, std::memory_order_relaxed);

    // DirectX 11: the frame's depth and vectors finished, the scene's part of the picture across, the fence the
    // queue waits for.
    capture_ = live11::Capture{};
    captured_ = live11::CaptureFrame(capture_);
    {
        const Unpredicated unpredicated(context_.Get());
        const D3D11_BOX box{pass.x, pass.y, 0, pass.x + pass.width, pass.y + pass.height, 1};
        context_->CopySubresourceRegion(scene11_.Get(), 0, 0, 0, 0, pass.picture, 0, &box);
    }
    uint64_t value = sharedValue_ + 1;
    HRESULT hr = context4_->Signal(sharedFence11_.Get(), value);
    if (FAILED(hr)) {
        if (First(eSceneSync)) Log(L"TAA event: the shared fence's signal on DirectX 11 failed 0x%08X", unsigned(hr));
        return skip("signal");
    }
    sharedValue_ = value;
    context_->Flush();
    hr = queue_->Wait(sharedFence12_.Get(), value);
    if (FAILED(hr)) return skip("queue_wait");
    Translate();

    // The feed: composition and DLSS on the bridge queue.
    live::SceneColor scene{};
    scene.texture = scene12_.Get();
    scene.state = D3D12_RESOURCE_STATE_COMMON;
    scene.width = pass.width;
    scene.height = pass.height;
    scene.format = pass.format;
    LARGE_INTEGER fed{}, done{};
    QueryPerformanceCounter(&fed);
    tScene = this;
    const bool shown = handler(scene, upscaled12_.Get());
    tScene = nullptr;
    QueryPerformanceCounter(&done);
    if (!shown) return skip("dlss_not_run");
    const SceneTime time(began.QuadPart, done.QuadPart - fed.QuadPart);

    // DirectX 12 wrote DLSS's image: the game's context waits for it on the GPU and copies it over the pass's output.
    value = sharedValue_ + 1;
    hr = queue_->Signal(sharedFence12_.Get(), value);
    if (FAILED(hr)) return skip("queue_signal");
    sharedValue_ = value;
    hr = context4_->Wait(sharedFence11_.Get(), value);
    if (FAILED(hr)) {
        if (First(eSceneSync)) Log(L"TAA event: DirectX 11's wait for the queue failed 0x%08X", unsigned(hr));
        return skip("context_wait");
    }
    gSceneShown.fetch_add(1, std::memory_order_relaxed);
    {
        const Unpredicated unpredicated(context_.Get());
        context_->CopySubresourceRegion(pass.output, 0, 0, 0, 0, upscaled11_.Get(), 0, nullptr);
    }
    gSceneWhy.store("taa", std::memory_order_relaxed);
    return true;
}

bool OnTaaPass(const live11::TaaPass& pass) noexcept
{
    Chain* chain = nullptr;
    AcquireSRWLockShared(&gLiveLock);
    if (gLive && gLive->TryAddRef()) chain = gLive;
    ReleaseSRWLockShared(&gLiveLock);
    if (!chain) {
        gSceneWhy.store("no_bridge", std::memory_order_relaxed);
        live11::NoteTaaMiss("no_bridge");
        return false;
    }
    gSceneWhy.store("busy", std::memory_order_relaxed);   // TaaEvent's first refusal sets no reason of its own
    const bool done = chain->TaaEvent(pass);
    chain->Release();
    // globalfix.1: the observer's miss line says the bridge's reason.
    if (!done) live11::NoteTaaMiss(gSceneWhy.load(std::memory_order_relaxed));
    return done;
}
} // namespace

bool Create(const Request& request, IDXGISwapChain1** chain, const char*& why) noexcept
{
    why = "";
    if (chain) *chain = nullptr;
    if (!chain || !request.factory || !request.device || !request.window || !IsWindow(request.window)) {
        why = "arguments";
        return false;
    }
    bool unclaimed = false;
    if (!gClaimed.compare_exchange_strong(unclaimed, true, std::memory_order_acq_rel)) {
        why = "second_bridge";
        return false;
    }
    Chain* const created = new (std::nothrow) Chain();
    if (!created) {
        gClaimed.store(false, std::memory_order_release);
        why = "memory";
        return false;
    }
    const char* step = "";
    bool made = false;
    try { made = created->Init(request, step); }
    catch (...) { step = "exception"; }
    if (!made) {
        const HRESULT hr = created->Failure();
        // Undoes whatever was reached and gives the claim back: the game gets its own DirectX 11 chain.
        created->Release();
        why = step;
        if (gRefusalsLogged.fetch_add(1, std::memory_order_relaxed) < 8)
            Log(L"not created: step=%hs result=0x%08X (%ux%u format=%u samples=%u swap=%u usage=0x%X flags=0x%X seat=%hs)", step,
                unsigned(hr), request.desc.Width, request.desc.Height, unsigned(request.desc.Format), request.desc.SampleDesc.Count,
                unsigned(request.desc.SwapEffect), unsigned(request.desc.BufferUsage), request.desc.Flags,
                live_policy::SeatName(request.seat));
        return false;
    }
    *chain = created;
    // A chain asked for in exclusive fullscreen starts as the emulation of it.
    if (request.fullscreenGiven && !request.fullscreen.Windowed) created->SetFullscreenState(TRUE, nullptr);
    return true;
}

bool Active() noexcept { return gActive.load(std::memory_order_acquire); }
ID3D12Device* Device() noexcept { return gDevice.load(std::memory_order_acquire); }
ID3D12CommandQueue* Queue() noexcept { return gQueue.load(std::memory_order_acquire); }

bool Capture(live::SceneCapture& out) noexcept
{
    const Chain* const chain = tPresenting ? tPresenting : tScene;
    if (!chain) return false;
    out = chain->Scene();
    return true;
}

void SetSceneHandler(SceneHandler handler) noexcept
{
    gSceneHandler.store(handler, std::memory_order_release);
}

void SceneEvent() noexcept
{
    Chain* chain = nullptr;
    AcquireSRWLockShared(&gLiveLock);
    if (gLive && gLive->TryAddRef()) chain = gLive;
    ReleaseSRWLockShared(&gLiveLock);
    if (!chain) {
        gSceneEvents.fetch_add(1, std::memory_order_relaxed);
        gSceneWhy.store("no_bridge", std::memory_order_relaxed);
        return;
    }
    chain->SceneEvent();
    chain->Release();
}

const char* SceneWhy() noexcept
{
    return gSceneWhy.load(std::memory_order_relaxed);
}

bool GameUpscale(const live11::TaaPass& pass) noexcept
{
    return OnTaaPass(pass);
}

void DescribeScene(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    const uint64_t timed = gSceneTimed.exchange(0, std::memory_order_relaxed);
    const uint64_t ticks = gSceneTicks.exchange(0, std::memory_order_relaxed);
    const uint64_t feed = gSceneFeedTicks.exchange(0, std::memory_order_relaxed);
    const uint64_t most = gSceneMaxTicks.exchange(0, std::memory_order_relaxed);
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const double toMs = frequency.QuadPart > 0 ? 1000.0 / double(frequency.QuadPart) : 0.0;
    snprintf(text, count, "events=%llu shown=%llu last=%s camera=%ux%u cpu_ms=%.2f/%.2f feed_ms=%.2f",
        static_cast<unsigned long long>(gSceneEvents.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(gSceneShown.load(std::memory_order_relaxed)), gSceneWhy.load(std::memory_order_relaxed),
        gSceneWidth.load(std::memory_order_relaxed), gSceneHeight.load(std::memory_order_relaxed),
        timed ? double(ticks) * toMs / double(timed) : 0.0, double(most) * toMs, timed ? double(feed) * toMs / double(timed) : 0.0);
}

bool Color(live::SceneColor& out) noexcept
{
    out = live::SceneColor{};
    const Chain* const chain = tPresenting;
    return chain && chain->Colour(out);
}

void Describe(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    AcquireSRWLockShared(&gSummaryLock);
    const Summary summary = gSummary;
    ReleaseSRWLockShared(&gSummaryLock);
    if (!summary.valid) {
        snprintf(text, count, "bridge none");
        return;
    }
    char observer[320]{};
    live11::Describe(observer, std::size(observer));
    // The presentation chain's size, while it is not the game's.
    char output[32]{};
    if (summary.outputWidth != summary.width || summary.outputHeight != summary.height)
        snprintf(output, std::size(output), " out=%ux%u", summary.outputWidth, summary.outputHeight);
    snprintf(text, count, "bridge %ux%u%s fmt=%u->%u msaa=%u swap=%s tear=%d fs=%d wait=fence | %s", summary.width, summary.height,
        output, summary.gameFormat, summary.presentFormat, summary.samples, summary.swap, summary.tearing, summary.fullscreen,
        observer);
}
}
