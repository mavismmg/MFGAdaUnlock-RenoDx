// SceneFeed live, DirectX 11 bridge (live_bridge.h): the swap chain a DirectX 11 game holds while a DirectX 12 chain
// on its window presents its frames. This is the DirectX 11 front; the DirectX 12 half is Back (bridge_back.h, V1.8.1).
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
#include "scene_feed/bridge_back.h"
#include "scene_feed/live_d3d11.h"
#include "scene_feed/live_host.h"
#include "ui_host.h"
#include "scene_feed_dxbc/stretch.h"
#include <d3d11_4.h>
#include <d3d12.h>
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

// The reference count during the destructor: a call that arrives then must not start a second one.
constexpr ULONG kTeardownRefs = 0x40000000;
constexpr wchar_t kHiddenClass[] = L"RTXMFGSceneFeedBridgeHidden";
// What a game may ask of its back buffer. That buffer is the hidden chain's, made with the game's own description, so
// each use is a real one; the image leaves it by a copy. Unordered access: Frostbite writes its back buffer from
// compute shaders (Mirror's Edge Catalyst, usage 0x430).
constexpr UINT kGameUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_BACK_BUFFER
    | DXGI_USAGE_UNORDERED_ACCESS;
// Not for a chain on a window nobody sees: there is no display mode to switch, and a waitable chain throttles on
// presents the hidden chain never makes.
constexpr UINT kHiddenDropped = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
constexpr LONG_PTR kFrameStyle = WS_CAPTION | WS_THICKFRAME;
constexpr LONG_PTR kFrameExStyle = WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
// How often a present looks at the window's client area (Request::outputAtWindow).
constexpr ULONGLONG kWindowCheckMs = 250;

std::atomic<uint32_t> gRefusalsLogged{0};

// ---------------------------------------------------------------- process-wide state
class Chain;
// The chain the game renders with, for SceneEvent, which arrives on the game's render thread with nothing of the
// bridge's in hand. Published once the chain can carry a frame and withdrawn first thing in its destructor; a scene
// event takes a reference only while the chain is not on its way out (Chain::TryAddRef).
SRWLOCK gLiveLock = SRWLOCK_INIT;
Chain* gLive = nullptr;
std::atomic<SceneHandler> gSceneHandler{nullptr};
// The observer's TAA handler (live11::SetTaaHandler, alpha.29): the live chain's PassEvent, as SceneEvent finds it.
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
class Chain final : public IDXGISwapChain4, private Back
{
public:
    Chain() noexcept { InitializeCriticalSection(&lock_); }

    // Create's steps, in order. False: `why` names the step, Failure() its result, and the destructor undoes what
    // was reached.
    bool Init(const Request& request, const char*& why);
    HRESULT Failure() const noexcept { return failure_; }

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
    // `read`: Unity's scaling draw, handed DLSS's image to read; null: an anti-aliasing pass, its output written over.
    bool PassEvent(const live11::ColourPass& pass, ID3D11ShaderResourceView** read) noexcept;
    // gameprofile.4: the pass's picture over the whole of its output, filtered and no more: for a frame DLSS does not run
    // on, where the game would leave the picture in a corner. False: the picture is as large as the screen, or it failed.
    bool StretchOver(const live11::ColourPass& pass) noexcept;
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
    // What a fullscreen switch does to the game's window, decided under the lock and applied outside it.
    struct WindowChange
    {
        bool switched = false, apply = false, fullscreen = false;
        LONG_PTR styleClear = 0, styleSet = 0, exStyleClear = 0, exStyleSet = 0;
        RECT rect{};
    };

    ~Chain();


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
    // `upscaled`: the format of the image DLSS's goes into, where it is not the picture's: a direct pass's back buffer, or
    // floats an 8-bit picture is written into (taatone.1).
    bool EnsureSceneTextures(uint32_t width, uint32_t height, DXGI_FORMAT format, DXGI_FORMAT upscaled = DXGI_FORMAT_UNKNOWN) noexcept
    {
        if (upscaled == DXGI_FORMAT_UNKNOWN) upscaled = format;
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
        if (SUCCEEDED(hr) && (!upscaled11_ || upscaledFormat_ != upscaled)) {
            Opened old{upscaled12_, nullptr, 0};
            Retire(old);
            upscaled12_.Reset();
            ReleaseScaleRead();
            upscaled11_.Reset();
            upscaledFormat_ = DXGI_FORMAT_UNKNOWN;
            hr = CreateShared(gameDesc_.Width, gameDesc_.Height, upscaled, upscaled11_, upscaled12_);
            if (SUCCEEDED(hr)) upscaledFormat_ = upscaled;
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
        ReleaseScaleRead();
        upscaled11_.Reset();
        sceneWidth_ = sceneHeight_ = 0;
        sceneFormat_ = upscaledFormat_ = DXGI_FORMAT_UNKNOWN;
    }
    // urpdirect.1: DLSS's image as the game's scaling draw reads its own, in `format`, the format of the game's view. An
    // sRGB view decodes what it reads and the shared texture is linear UNORM, so that one is read from a typeless copy.
    bool EnsureScaleRead(DXGI_FORMAT format) noexcept
    {
        if (scaleRead_ && scaleFormat_ == format) return true;
        ReleaseScaleRead();
        ComPtr<ID3D11Texture2D> srgb;
        if (UnormTwin(format) != format) {
            D3D11_TEXTURE2D_DESC desc{};
            upscaled11_->GetDesc(&desc);
            desc.Format = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_B8G8R8A8_TYPELESS;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = 0;
            if (FAILED(device11_->CreateTexture2D(&desc, nullptr, &srgb))) return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC read{};
        read.Format = format;
        read.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        read.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> view;
        if (FAILED(device11_->CreateShaderResourceView(srgb ? srgb.Get() : upscaled11_.Get(), &read, &view))) return false;
        scaleSrgb_ = srgb;
        scaleRead_ = view;
        scaleFormat_ = format;
        return true;
    }
    void ReleaseScaleRead() noexcept
    {
        scaleRead_.Reset();
        scaleSrgb_.Reset();
        scaleFormat_ = DXGI_FORMAT_UNKNOWN;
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
    HRESULT Lost() noexcept override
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
        List* const entry = BeginCarry(result);
        if (!entry) return false;
        const auto abandon = [&](uint32_t reason, const wchar_t* step, HRESULT hr) { return Abandon(*entry, reason, step, hr, result); };

        // DirectX 11: the image into the texture both devices see, then the fence value the queue waits for.
        ComPtr<ID3D11Texture2D> back;
        HRESULT hr = hiddenChain_->GetBuffer(0, IID_PPV_ARGS(&back));
        if (FAILED(hr) || !back) return abandon(eBackBuffer, L"the hidden chain's GetBuffer", hr);
        if (observer_) live11::PresentedTexture(back.Get(),&capture_);
        // urpdirect.1: DLSS's image went into a target of the game's that did not reach the screen this time.
        if (capture_.scaleLost) gSceneWhy.store("unity_scale_not_presented", std::memory_order_relaxed);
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
        return Carry(*entry, value, result);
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
        if (sync > 4 || Presenting()) return DXGI_ERROR_INVALID_CALL;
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
            result = PresentInner(sync, presentFlags);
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
        if (Presenting() == this) return DXGI_ERROR_INVALID_CALL;   // from inside the presentation chain's Present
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

    // The game's side.
    ComPtr<ID3D11Device> device11_;
    ComPtr<ID3D11Device5> device11_5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    // StretchOver's own objects, made at its first use.
    ComPtr<ID3DDeviceContextState> stretchState_;
    ComPtr<ID3D11VertexShader> stretchVertex_;
    ComPtr<ID3D11PixelShader> stretchPixel_;
    ComPtr<ID3D11SamplerState> stretchSampler_;
    ComPtr<ID3D11Texture2D> stretchSource_;
    ComPtr<ID3D11ShaderResourceView> stretchView_;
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

    // The fence and the image, on DirectX 11.
    ComPtr<ID3D11Fence> sharedFence11_;
    ComPtr<ID3D11Texture2D> colour11_, resolve11_;

    // The scene event's textures, both made on DirectX 11 and opened on DirectX 12: the camera's image at its own size
    // (DLSS's input), and DLSS's image at the back buffer's size (copied over the back buffer).
    ComPtr<ID3D11Texture2D> scene11_, upscaled11_;
    uint32_t sceneWidth_ = 0, sceneHeight_ = 0;
    DXGI_FORMAT sceneFormat_ = DXGI_FORMAT_UNKNOWN, upscaledFormat_ = DXGI_FORMAT_UNKNOWN;
    // urpdirect.1: upscaled11_ as the game's scaling draw reads it (EnsureScaleRead).
    ComPtr<ID3D11ShaderResourceView> scaleRead_;
    ComPtr<ID3D11Texture2D> scaleSrgb_;
    DXGI_FORMAT scaleFormat_ = DXGI_FORMAT_UNKNOWN;
    bool scaleLogged_ = false;

    // The observer and its textures.
    bool observer_ = false, captured_ = false;
    live11::Capture capture_{};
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
    if (!MakeDevice(adapterDesc.AdapterLuid, why)) return false;

    // c. The fence both devices see (DirectX 11 signals it, the queue waits for it), and the queue's own.
    HANDLE handle = nullptr;
    if (!MakeSharedFence(handle, why)) return false;
    hr = device11_5_->OpenSharedFence(handle, IID_PPV_ARGS(&sharedFence11_));
    if (handle) CloseHandle(handle);
    if (FAILED(hr) || !sharedFence11_) return failed("shared_fence", hr);
    if (!MakeLists(why)) return false;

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
    if (!MakePresentChain(why)) return false;

    // g. The observer. Without it frames still present; there is nothing to feed.
    observer_ = live11::Attach(device11_.Get(), context_.Get(), gameDesc_.Width, gameDesc_.Height);
    // Unreal's anti-aliasing pass comes here for DLSS to take its place (alpha.29, PassEvent).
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
    ReleaseBack();
    // The DirectX 11 side: what was shared, then the hidden chain and its window. A window is destroyed by the
    // thread that made it; from another thread it is asked to close itself.
    sharedFence11_.Reset();
    colour11_.Reset();
    resolve11_.Reset();
    scene11_.Reset();
    ReleaseScaleRead();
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
        Withdraw();
    }
    DeleteCriticalSection(&lock_);
    Unclaim();
}

// On the game's render thread, in the middle of its frame (live_bridge.h SceneEvent).
void Chain::SceneEvent() noexcept
{
    const Call call(this);
    if (Presenting() || InScene()) return;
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
    const bool shown = RunSceneHandler(handler, scene, upscaled12_.Get());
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
// urpdirect.1, `read` set: the same work at the draw with which Unity's Universal pipeline is about to stretch its scaled
// camera image over a target of the back buffer's size (live_bridge.h ScaleEvent). Nothing is copied into the output:
// `*read` is DLSS's image for that draw to read. True: it is set.
bool Chain::PassEvent(const live11::ColourPass& pass, ID3D11ShaderResourceView** read) noexcept
{
    const Call call(this);
    if (Presenting() || InScene() || !pass.picture || !pass.output) return false;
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
    // A direct pass's picture may be packed floats: its output says what DLSS writes.
    const bool packed = pass.direct && pass.format == DXGI_FORMAT_R11G11B10_FLOAT;
    // taatone.1: an 8-bit picture whose pass writes floats. The picture crosses as stored, DLSS's image is made in the
    // output's format, and the feed writes it the way the game's pass does.
    const bool toned = !read && !pass.direct && live_policy::ToneOutput(pass.format, pass.outputFormat);
    // URP's HDR camera image is R11G11B10_FLOAT by default; no back buffer is, so the scene event never sees it.
    // indiefix.2: Unreal Engine 5.4's anti-aliasing reads that format too and writes R16G16B16A16_FLOAT. No copy goes
    // between the two, and none is made: DLSS reads the one and its image is made in the other.
    const bool widened = !read && !pass.direct && live11::SeparateTaaOutput(pass.format, pass.outputFormat);
    const DXGI_FORMAT format = read ? UnormTwin(pass.format)
        : toned ? UnormTwin(live_policy::TypedColour(pass.format)) : pass.format;
    if ((!SupportedFormat(format) && !packed && !widened && !(read && format == DXGI_FORMAT_R11G11B10_FLOAT))
        || (pass.direct && !SupportedFormat(pass.outputFormat))) return skip("taa_format");
    if (read) {
        // The output is the back buffer, or a target the observer has seen reach it unchanged (URP's own intermediate).
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(hiddenChain_->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return skip("back_buffer");
        if (back.Get() != pass.output && !live11::ScaleIntermediate(pass.output, back.Get())) return skip("scale_offscreen");
        // The whole of a smaller picture of the window's shape.
        const double shaped = double(pass.width) * double(gameDesc_.Height) / double(gameDesc_.Width);
        if (pass.x || pass.y || pass.width >= gameDesc_.Width || pass.height >= gameDesc_.Height
            || std::fabs(shaped - double(pass.height)) > 1.5) return skip("scale_shape");
        if (input.Width != pass.width || input.Height != pass.height || !live_policy::CopiesTo(input.Format, format))
            return skip("scale_input_format");
    }
    if (toned && (pass.x || pass.y || pass.width != pass.outputWidth || pass.height != pass.outputHeight)) return skip("taa_part");
    if (!EnsureSceneTextures(pass.width, pass.height, format, toned || widened || pass.direct ? pass.outputFormat : format))
        return skip("textures");
    if (read && !EnsureScaleRead(pass.format)) return skip("scale_view");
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
    scene.format = format;
    scene.display = pass.direct && pass.outputFormat != DXGI_FORMAT_R16G16B16A16_FLOAT;
    scene.decodeOutput = toned && pass.decodedOutput;
    // Unity stores a render texture upside down on Direct3D; the draw this stands in for turns it over.
    scene.upsideDown = read != nullptr;
    LARGE_INTEGER fed{}, done{};
    QueryPerformanceCounter(&fed);
    const bool shown = RunSceneHandler(handler, scene, upscaled12_.Get());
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
    if (read) {
        if (scaleSrgb_) {
            const Unpredicated unpredicated(context_.Get());
            context_->CopyResource(scaleSrgb_.Get(), upscaled11_.Get());
        }
        if (!scaleLogged_) {
            scaleLogged_ = true;
            Log(L"Unity's scaling draw reads DLSS's image: %ux%u -> %ux%u, view format %u, camera format %u", pass.width, pass.height,
                pass.outputWidth, pass.outputHeight, unsigned(pass.format), unsigned(input.Format));
        }
        gSceneWhy.store("unity_scale_draw", std::memory_order_relaxed);
        return SUCCEEDED(scaleRead_.CopyTo(read));
    }
    {
        const Unpredicated unpredicated(context_.Get());
        context_->CopySubresourceRegion(pass.output, 0, 0, 0, 0, upscaled11_.Get(), 0, nullptr);
    }
    gSceneWhy.store("taa", std::memory_order_relaxed);
    return true;
}

std::atomic<uint64_t> gDirectPasses{0};

bool Chain::StretchOver(const live11::ColourPass& pass) noexcept
{
    const Call call(this);
    if (Presenting() || InScene() || !pass.picture || !pass.output || !pass.width || !pass.height
        || (pass.width >= pass.outputWidth && pass.height >= pass.outputHeight)) return false;
    D3D11_TEXTURE2D_DESC input{};
    pass.picture->GetDesc(&input);
    if (input.SampleDesc.Count != 1 || pass.x > input.Width || pass.y > input.Height || pass.width > input.Width - pass.x
        || pass.height > input.Height - pass.y) return false;
    const auto failed = [&](const char* step, HRESULT hr) {
        if (First(eStretchOver)) Log(L"a frame without DLSS could not be stretched over the screen: %hs 0x%08X", step, unsigned(hr));
        return false;
    };
    HRESULT hr = S_OK;
    if (!stretchState_) {
        ComPtr<ID3D11Device1> device;
        const D3D_FEATURE_LEVEL level = device11_->GetFeatureLevel();
        D3D_FEATURE_LEVEL chosen{};
        const UINT flags = device11_->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED
            ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        hr = device11_.As(&device);
        if (SUCCEEDED(hr)) hr = device11_->CreateVertexShader(dxbc::StretchVS.pShaderBytecode, dxbc::StretchVS.BytecodeLength, nullptr, &stretchVertex_);
        if (SUCCEEDED(hr)) hr = device11_->CreatePixelShader(dxbc::StretchPS.pShaderBytecode, dxbc::StretchPS.BytecodeLength, nullptr, &stretchPixel_);
        if (SUCCEEDED(hr)) hr = device11_->CreateSamplerState(&sampler, &stretchSampler_);
        if (SUCCEEDED(hr)) hr = device->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &stretchState_);
        if (FAILED(hr)) return failed("objects", hr);
    }
    D3D11_TEXTURE2D_DESC held{};
    if (stretchSource_) stretchSource_->GetDesc(&held);
    if (!stretchSource_ || held.Width != pass.width || held.Height != pass.height || held.Format != input.Format) {
        stretchView_.Reset();
        stretchSource_.Reset();
        held = {};
        held.Width = pass.width;
        held.Height = pass.height;
        held.MipLevels = held.ArraySize = 1;
        held.Format = input.Format;
        held.SampleDesc.Count = 1;
        held.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        hr = device11_->CreateTexture2D(&held, nullptr, &stretchSource_);
        if (SUCCEEDED(hr)) hr = device11_->CreateShaderResourceView(stretchSource_.Get(), nullptr, &stretchView_);
        if (FAILED(hr)) {
            stretchSource_.Reset();
            return failed("source", hr);
        }
    }
    ComPtr<ID3D11RenderTargetView> target;
    hr = device11_->CreateRenderTargetView(pass.output, nullptr, &target);
    if (FAILED(hr)) return failed("target", hr);
    const Unpredicated unpredicated(context_.Get());
    const D3D11_BOX box{pass.x, pass.y, 0, pass.x + pass.width, pass.y + pass.height, 1};
    context_->CopySubresourceRegion(stretchSource_.Get(), 0, 0, 0, 0, pass.picture, 0, &box);
    // The game's whole state steps aside for the draw and comes back untouched.
    ComPtr<ID3DDeviceContextState> previous;
    context4_->SwapDeviceContextState(stretchState_.Get(), &previous);
    if (!previous) return failed("state", E_FAIL);
    const D3D11_VIEWPORT view{0.0f, 0.0f, float(pass.outputWidth), float(pass.outputHeight), 0.0f, 1.0f};
    context_->RSSetViewports(1, &view);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(stretchVertex_.Get(), nullptr, 0);
    context_->PSSetShader(stretchPixel_.Get(), nullptr, 0);
    context_->PSSetSamplers(0, 1, stretchSampler_.GetAddressOf());
    context_->PSSetShaderResources(0, 1, stretchView_.GetAddressOf());
    context_->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
    context_->Draw(3, 0);
    context_->ClearState();
    context4_->SwapDeviceContextState(previous.Get(), nullptr);
    return true;
}

// The live chain's PassEvent; false with gSceneWhy saying why.
bool RunPass(const live11::ColourPass& pass, ID3D11ShaderResourceView** read) noexcept
{
    Chain* chain = nullptr;
    AcquireSRWLockShared(&gLiveLock);
    if (gLive && gLive->TryAddRef()) chain = gLive;
    ReleaseSRWLockShared(&gLiveLock);
    if (!chain) {
        gSceneWhy.store("no_bridge", std::memory_order_relaxed);
        return false;
    }
    gSceneWhy.store("busy", std::memory_order_relaxed);   // PassEvent's first refusal sets no reason of its own
    bool done = chain->PassEvent(pass, read);
    if (!done && pass.direct) done = chain->StretchOver(pass);
    if (done && pass.direct) gDirectPasses.fetch_add(1, std::memory_order_release);
    chain->Release();
    return done;
}

bool OnTaaPass(const live11::TaaPass& pass) noexcept
{
    const bool done = RunPass(pass, nullptr);
    // globalfix.1: the observer's miss line says the bridge's reason.
    if (!done) live11::NoteTaaMiss(gSceneWhy.load(std::memory_order_relaxed));
    return done;
}
} // namespace

uint64_t DirectPasses() noexcept { return gDirectPasses.load(std::memory_order_acquire); }

bool Create(const Request& request, IDXGISwapChain1** chain, const char*& why) noexcept
{
    why = "";
    if (chain) *chain = nullptr;
    if (!chain || !request.factory || !request.device || !request.window || !IsWindow(request.window)) {
        why = "arguments";
        return false;
    }
    if (!Claim()) {
        why = "second_bridge";
        return false;
    }
    Chain* const created = new (std::nothrow) Chain();
    if (!created) {
        Unclaim();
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

bool ScaleEvent(const live11::ColourPass& pass, ID3D11ShaderResourceView** read) noexcept
{
    if (!read) return false;
    *read = nullptr;
    return RunPass(pass, read);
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
