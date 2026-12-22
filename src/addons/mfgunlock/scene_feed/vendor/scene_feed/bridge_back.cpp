// SceneFeed live: the DirectX 12 half of a bridge (bridge_back.h).
#include "scene_feed/bridge_back.h"
#include "d3d12_fence.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "scene_feed/live_bridge.h"
#include "scene_feed/live_host.h"
#include "scene_feed/seat_dlssg.h"
#include "single_module.h"
#include "scene_feed_dxbc/stretch.h"
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace scene_feed::bridge
{
namespace
{
// The longest a present waits for the oldest list before it gives the frame up.
constexpr DWORD kListWaitMs = 2000;
// The longest a resize or the final release waits for the queue before it lets go of what the queue used.
constexpr DWORD kIdleWaitMs = 2000;
std::atomic<uint32_t> gLogged{0};

// ---------------------------------------------------------------- process-wide state
// One bridge per process: claimed for the whole of a front's creation and until the chain's last reference has gone.
std::atomic<bool> gClaimed{false};
// What the feed asks for. Published before the presentation chain is created (the feed attaches from inside that
// call) and withdrawn after that chain was released.
std::atomic<bool> gActive{false};
std::atomic<ID3D12Device*> gDevice{nullptr};
std::atomic<ID3D12CommandQueue*> gQueue{nullptr};
// MFG Unlock: ReShade's wrapper of the device the private Streamline was started on (kept for the process with it).
ID3D12Device* gWrappedDevice = nullptr;
// The bridge whose presentation chain is presenting on this thread: the feed asks for the capture from inside that
// call, while this thread holds the front's lock.
thread_local Back* tPresenting = nullptr;
// The bridge whose scene event is calling the feed's handler on this thread (SceneEvent): the feed asks for the
// capture from inside it, as it does inside a present.
thread_local Back* tScene = nullptr;

void LogV(const wchar_t* format, va_list arguments) noexcept
{
    wchar_t line[1000] = L"SCENEFEED_LIVE bridge ";
    const size_t used = wcslen(line);
    _vsnwprintf_s(line + used, std::size(line) - used, _TRUNCATE, format, arguments);
    single_module::Log(line);
}
bool SameLuid(const LUID& left, const LUID& right) noexcept
{
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
}
}

void Log(const wchar_t* format, ...) noexcept
{
    va_list arguments;
    va_start(arguments, format);
    LogV(format, arguments);
    va_end(arguments);
}
bool First(uint32_t reason) noexcept { return !(gLogged.fetch_or(reason, std::memory_order_acq_rel) & reason); }

bool Claim() noexcept
{
    bool unclaimed = false;
    return gClaimed.compare_exchange_strong(unclaimed, true, std::memory_order_acq_rel);
}
void Unclaim() noexcept { gClaimed.store(false, std::memory_order_release); }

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
DXGI_FORMAT UnormTwin(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return format;
    }
}
void ClientSize(HWND window, UINT& width, UINT& height) noexcept
{
    RECT client{};
    GetClientRect(window, &client);
    width = client.right > client.left ? UINT(client.right - client.left) : 8u;
    height = client.bottom > client.top ? UINT(client.bottom - client.top) : 8u;
}

Back* Back::Presenting() noexcept { return tPresenting; }
Back* Back::InScene() noexcept { return tScene; }

bool Back::Colour(live::SceneColor& out) const noexcept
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

// ---------------------------------------------------------------- creation
bool Back::Failed(const char*& why, const char* step, HRESULT hr) noexcept
{
    why = step;
    failure_ = hr;
    return false;
}

bool Back::MakeDevice(const LUID& adapter, const char*& why)
{
    HRESULT hr = S_OK;
    const bool dlssg = seat_ == live_policy::Seat::eDlssg;
    if (dlssg && seat_dlssg::Started()) {
        // One Streamline per process: a later chain presents from the device it was started on.
        device12_ = seat_dlssg::Device();
        wrappedDevice_ = gWrappedDevice;
        if (!device12_) return Failed(why, "d3d12_device", E_FAIL);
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
        if (FAILED(hr) || !wrappedDevice_) return Failed(why, "d3d12_device", hr);
        if (!single_overlay::native::Unwrap(wrappedDevice_.Get(), device12_) || !device12_) return Failed(why, "d3d12_device_native", E_FAIL);
    }
    if (!SameLuid(device12_->GetAdapterLuid(), adapter)) return Failed(why, "adapter", E_FAIL);
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (dlssg) {
        if (!seat_dlssg::Started()) {
            const char* step = "";
            if (!seat_dlssg::Start(device12_.Get(), false, step)) return Failed(why, step && step[0] ? step : "seat_start", E_FAIL);
            // Streamline is never shut down, so the device it was started on stays for the process, whatever
            // becomes of this chain.
            device12_->AddRef();
            gWrappedDevice = wrappedDevice_.Get();
            if (gWrappedDevice) gWrappedDevice->AddRef();
        }
    }
    {
        const single_overlay::InternalScope internal;
        hr = (wrappedDevice_ ? wrappedDevice_.Get() : device12_.Get())->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&wrappedQueue_));
    }
    if (SUCCEEDED(hr) && (!wrappedQueue_ || !single_overlay::native::Unwrap(wrappedQueue_.Get(), queue_))) hr = E_FAIL;
    if (FAILED(hr) || !queue_) return Failed(why, "queue", hr);
    return true;
}

bool Back::MakeSharedFence(HANDLE& handle, const char*& why)
{
    handle = nullptr;
    HRESULT hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&sharedFence12_));
    if (SUCCEEDED(hr)) hr = device12_->CreateSharedHandle(sharedFence12_.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr)) return Failed(why, "shared_fence", hr);
    return true;
}

bool Back::MakeLists(const char*& why)
{
    HRESULT hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ownFence_));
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
    if (FAILED(hr)) return Failed(why, "command_objects", hr);
    return true;
}

bool Back::MakePresentChain(const char*& why)
{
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
    HRESULT hr = live_host::CreatePresentChain(factory_.Get(), wrappedQueue_.Get(), window_, presentDesc, nullptr, &inner_);
    if (FAILED(hr) || !inner_) return Failed(why, "present_chain", hr);
    hr = inner_.As(&inner3_);
    if (FAILED(hr) || !inner3_) return Failed(why, "present_chain3", hr);
    inner_.As(&inner4_);
    if (!InnerMatches()) return Failed(why, "present_chain_desc", E_FAIL);
    copyReady_ = true;
    SettleColour();
    // Alt+Enter would take the presentation chain into a real fullscreen state behind the game's back, and a flip
    // chain does not present again until it is resized for it.
    factory_->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER);
    return true;
}

// ---------------------------------------------------------------- the queue's own fence, its lists, what they read
// A failed signal reserves a point. Retry it before resetting any allocator.
uint64_t Back::Mark() noexcept
{
    const uint64_t value = ++ownValue_;
    signalPending_ = FAILED(queue_->Signal(ownFence_.Get(), value));
    return value;
}

bool Back::WaitOwn(uint64_t value, DWORD milliseconds) noexcept
{
    return d3d12_fence::Wait(ownFence_.Get(), value, ownEvent_, milliseconds);
}

// A timeout cannot substitute for the game's device actually writing the shared texture.
bool Back::Drain() noexcept
{
    if (!queue_ || !ownFence_ || !ownEvent_) return true;
    const uint64_t value = Mark();
    return !signalPending_ && WaitOwn(value, kIdleWaitMs);
}

void Back::CollectRetired() noexcept
{
    if (retired_.empty()) return;
    const uint64_t completed = ownFence_->GetCompletedValue();
    if (completed == UINT64_MAX) return;
    std::erase_if(retired_, [completed](const Retired& entry) { return entry.after <= completed; });
}

// The feed's lists of the last present may still read the texture: it goes once the queue has passed this point.
void Back::Retire(Opened& slot) noexcept
{
    if (slot.resource) {
        const uint64_t after = Mark();
        try { retired_.push_back(Retired{slot.resource, after}); }
        catch (...) { (void)slot.resource.Detach(); }   // kept for the process rather than released early
    }
    slot = Opened{};
}

// The queue's next recording, open: its previous work has run.
Back::List* Back::NextList() noexcept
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

ID3D12Resource* Back::Open(Opened& slot, const SharedTexture& shared, uint32_t reason, const wchar_t* name) noexcept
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

// ---------------------------------------------------------------- the presentation chain's size, format, colour space
// The presentation chain is what the copy needs: the size decided for it, the shared texture's format.
bool Back::InnerMatches() noexcept
{
    DXGI_SWAP_CHAIN_DESC1 presented{};
    if (FAILED(inner_->GetDesc1(&presented))) return false;
    innerFormat_ = presented.Format;
    return presented.Width == outputWidth_ && presented.Height == outputHeight_ && presented.Format == presentFormat_;
}

// Request::outputAtWindow's rule for the game's buffers and the window as they are now: the client area when it
// is at least the game's back buffer both ways and larger one way, otherwise the game's size.
void Back::WantedOutput(UINT& width, UINT& height) const noexcept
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
void Back::DecideOutput() noexcept
{
    PrepareStretch();
    UINT width = 0, height = 0;
    WantedOutput(width, height);
    outputWidth_ = width;
    outputHeight_ = height;
    scaled_ = width != gameDesc_.Width || height != gameDesc_.Height;
}

// " out=WxH" for a log line while the presentation chain is larger than the game's back buffer.
void Back::OutputText(wchar_t* text, size_t count) const noexcept
{
    text[0] = L'\0';
    if (scaled_) _snwprintf_s(text, count, _TRUNCATE, L" out=%ux%u", outputWidth_, outputHeight_);
}

// Request::hdr10 for the shared texture's format now: converting while it is FP16.
void Back::DecideFormat() noexcept
{
    hdr10_ = hdr10Asked_ && twin_ == DXGI_FORMAT_R16G16B16A16_FLOAT;
    presentFormat_ = hdr10_ ? DXGI_FORMAT_R10G10B10A2_UNORM : twin_;
}

// While converting: the presentation chain's colour space is HDR10, set through the menu's layer (its interface is
// drawn in that space too). False: the chain does not take it here (the display is not in HDR), and the caller
// goes back to presenting FP16.
bool Back::SetInnerHdr10() noexcept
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
void Back::PutGameSpace() noexcept
{
    if (!gameSpaceSet_) return;
    UINT support = 0;
    if (SUCCEEDED(inner3_->CheckColorSpaceSupport(gameSpace_, &support)) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
        inner3_->SetColorSpace1(gameSpace_);
}

// After the presentation chain was made or resized: HDR10 while converting, and when that is refused the chain goes
// back to the shared texture's format (the feed follows the resize as it follows any other).
void Back::SettleColour() noexcept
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

// ---------------------------------------------------------------- the stretch
void Back::ReleaseStretch() noexcept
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
bool Back::CreateStretch(const char*& why, HRESULT& hr) noexcept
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

// Request::outputAtWindow and Request::hdr10 stand or fall with the stretch: when it cannot be made the
// presentation chain has the game's size and format for the rest of this chain's life, as if neither had been
// asked for.
void Back::PrepareStretch() noexcept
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

// The shared colour drawn over the whole of `target`, which is in RENDER_TARGET here. Each list has views of
// its own: the list that wrote them last has run (NextList), so nothing still reads them. The shared colour is
// promoted from COMMON for the draw and decays back when its list ends, as a copy source does.
void Back::Stretch(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* target) noexcept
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

// ---------------------------------------------------------------- a frame
Back::List* Back::BeginCarry(HRESULT& result) noexcept
{
    result = S_OK;
    if (!copyReady_) { result = Lost(); return nullptr; }   // said when it was lost
    List* const entry = NextList();
    if (!entry) {
        if (First(eListBusy)) Log(L"frames are being left out: the bridge queue's earlier work did not finish within %u ms", unsigned(kListWaitMs));
        result = Lost();
    }
    return entry;
}

bool Back::Abandon(List& entry, uint32_t reason, const wchar_t* step, HRESULT hr, HRESULT& result) noexcept
{
    entry.list->Close();
    if (First(reason)) Log(L"frames are being left out: %ls failed 0x%08X", step, unsigned(hr));
    result = Lost();
    return false;
}

bool Back::Carry(List& entry, uint64_t value, HRESULT& result) noexcept
{
    ID3D12GraphicsCommandList* const list = entry.list.Get();
    const auto abandon = [&](uint32_t reason, const wchar_t* step, HRESULT hr) { return Abandon(entry, reason, step, hr, result); };
    HRESULT hr = queue_->Wait(sharedFence12_.Get(), value);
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
    if (draw) Stretch(list, static_cast<uint32_t>(&entry - lists_.data()), target.Get());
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
    entry.done = Mark();
    return true;
}

HRESULT Back::PresentInner(UINT sync, UINT flags) noexcept
{
    tPresenting = this;
    const HRESULT result = inner_->Present(sync, flags);
    tPresenting = nullptr;
    return result;
}

bool Back::RunSceneHandler(bool (*handler)(const live::SceneColor&, ID3D12Resource*) noexcept, const live::SceneColor& scene,
    ID3D12Resource* target) noexcept
{
    tScene = this;
    const bool shown = handler(scene, target);
    tScene = nullptr;
    return shown;
}

// ---------------------------------------------------------------- the end
void Back::ReleaseBack() noexcept
{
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
}

void Back::Withdraw() noexcept
{
    if (published_) gActive.store(false, std::memory_order_release);
}

// ---------------------------------------------------------------- what the feed asks (live_bridge.h)
bool Active() noexcept { return gActive.load(std::memory_order_acquire); }
ID3D12Device* Device() noexcept { return gDevice.load(std::memory_order_acquire); }
ID3D12CommandQueue* Queue() noexcept { return gQueue.load(std::memory_order_acquire); }

bool Capture(live::SceneCapture& out) noexcept
{
    const Back* const bridge = tPresenting ? tPresenting : tScene;
    if (!bridge) return false;
    out = bridge->Scene();
    return true;
}

bool Color(live::SceneColor& out) noexcept
{
    out = live::SceneColor{};
    const Back* const bridge = tPresenting;
    return bridge && bridge->Colour(out);
}
}
