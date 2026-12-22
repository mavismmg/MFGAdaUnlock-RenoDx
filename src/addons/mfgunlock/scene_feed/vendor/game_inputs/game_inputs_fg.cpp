// Game inputs (V1.8): the game's frame generation taken over (game_inputs.h, "Frame generation taken over").
//
// One taken-over swap chain per process (a Generation), as the feed serves one chain. The game holds contexts or
// handles that are objects of the tap's (Taken); every call of the game's on them is answered here and never reaches
// AMD's or Intel's runtime. What the game hands over per frame goes into a small ring of records: depth and vectors
// are copied on the game's list when it hands them over with one (FidelityFX prepare; XeFG tags valid only now), or
// at the present on the feed's list when they stay valid until the present (XeFG's other tags).
#include "game_inputs/game_inputs_internal.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <xefg_swapchain.h>
#include <xefg_swapchain_d3d12.h>
#include <xefg_swapchain_debug.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

namespace game_inputs
{
using Microsoft::WRL::ComPtr;

namespace
{
std::atomic<TakeoverQuery> gQuery{nullptr};
std::atomic<uint32_t> gTakenCount{0};
std::atomic<const char*> gWhy{""};

constexpr uint64_t kMagic = 0x4f4b54474d465452ull;
constexpr size_t kRing = 4;
constexpr uint64_t kRetireAfter = 8;   // presents a replaced copy texture is kept for (a list may still read it)

struct Copy
{
    ComPtr<ID3D12Resource> texture;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t width = 0;
    uint32_t height = 0;
};

// One frame's inputs as the game handed them over.
struct Record
{
    uint64_t sequence = 0;               // 0: empty
    uint64_t frameId = 0;
    Call call;                           // its resources point at the game's (valid for the hand-over only)
    Copy depth, motion, hudless, ui;     // copies (NON_PIXEL_SHADER_RESOURCE between uses)
    bool depthCopied = false, motionCopied = false, hudlessCopied = false, uiCopied = false;
    // Handed over valid until the present (no list): copied (depth, vectors) or referenced (HUD-less, interface) there.
    Image12 depthLater, motionLater, hudlessLater, uiLater;
    bool constants = false;              // XeFG: its frame constants came
};

struct Generation
{
    Runtime runtime = Runtime::eNone;
    HWND window = nullptr;
    ComPtr<ID3D12Device> device;
    bool enabled = false;
    // FidelityFX: the frame generation context's creation and the last configuration.
    uint32_t flags = 0;
    bool flagsKnown = false;
    uint32_t displayWidth = 0, displayHeight = 0;
    abi::ffx::PresentCallback callback = nullptr;
    void* callbackContext = nullptr;
    ID3D12Resource* hudless = nullptr;
    uint32_t hudlessState = 0;
    ID3D12Resource* ui = nullptr;
    uint32_t uiState = 0;
    bool premultiplied = false;
    // XeFG: its initialisation and the present id it was told last.
    uint32_t xefgFlags = 0;
    uint32_t uiMode = 0;
    uint32_t presentId = 0;
    bool presentIdKnown = false;
    xefg_swapchain_d3d12_init_params_t init{};
    // The frames.
    std::array<Record, kRing> ring{};
    uint64_t sequence = 0, consumed = 0, presents = 0;
    std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> retired;
    Camera camera, cameraBefore;
    uint64_t cameraFrame = 0;
};

enum class Kind : uint32_t { eFfxSwapChain = 1, eFfxGeneration = 2, eXefg = 3 };
struct Taken
{
    uint64_t magic = kMagic;
    Kind kind = Kind::eFfxSwapChain;
    IDXGISwapChain* chain = nullptr;     // XeFG: a reference of its own; FidelityFX: the game's (not held)
    bool owned = false;
    ComPtr<ID3D12Device> device;
};

std::mutex gMutex;
std::unique_ptr<Generation> gGeneration;
std::unordered_set<Taken*> gTaken;

Taken* Find(void* pointer) noexcept
{
    auto* const taken = static_cast<Taken*>(pointer);
    return pointer && gTaken.contains(taken) ? taken : nullptr;
}

HWND WindowOf(IDXGISwapChain* chain) noexcept
{
    DXGI_SWAP_CHAIN_DESC desc{};
    return chain && SUCCEEDED(chain->GetDesc(&desc)) ? desc.OutputWindow : nullptr;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = subresource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

void Retire(Generation& g, ComPtr<ID3D12Resource> texture) noexcept
{
    if (texture) g.retired.emplace_back(g.presents, std::move(texture));
}

// Records a copy of subresource 0 of the part of `from` (which starts at the origin) on `list` into `copy`, made again
// when the shape changes. False: nothing recorded.
bool CopyInto(Generation& g, ID3D12GraphicsCommandList* list, const Image12& from, bool depth, Copy& copy) noexcept
{
    if (!list || !from.resource || from.x || from.y) return false;
    const D3D12_RESOURCE_DESC desc = from.resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1) return false;
    const DXGI_FORMAT format = depth ? DXGI_FORMAT(DepthFamily(uint32_t(desc.Format))) : desc.Format;
    if (format == DXGI_FORMAT_UNKNOWN) return false;
    if (!copy.texture || copy.format != format || copy.width != desc.Width || copy.height != desc.Height) {
        ComPtr<ID3D12Device> device;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !device) return false;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC made{};
        made.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        made.Width = desc.Width;
        made.Height = desc.Height;
        made.DepthOrArraySize = 1;
        made.MipLevels = 1;
        made.Format = format;
        made.SampleDesc.Count = 1;
        // A depth texture's copy stays a depth-stencil texture of the typeless family when the game's is one.
        made.Flags = depth && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                                                                                  : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> fresh;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &made, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                nullptr, IID_PPV_ARGS(&fresh))) || !fresh)
            return false;
        Retire(g, std::move(copy.texture));
        copy.texture = std::move(fresh);
        copy.format = format;
        copy.width = desc.Width;
        copy.height = desc.Height;
    }
    // From here to the last barrier nothing may fail: the game's texture ends in the state it was found in.
    const auto found = D3D12_RESOURCE_STATES(from.state);
    const bool move = (from.state & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    D3D12_RESOURCE_BARRIER barriers[2];
    UINT count = 0;
    if (move) barriers[count++] = Transition(from.resource, 0, found, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barriers[count++] = Transition(copy.texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(count, barriers);
    D3D12_TEXTURE_COPY_LOCATION destination{}, source{};
    destination.pResource = copy.texture.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = 0;
    source.pResource = from.resource;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    count = 0;
    if (move) barriers[count++] = Transition(from.resource, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, found);
    barriers[count++] = Transition(copy.texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(count, barriers);
    return true;
}

// The record of `frameId`: the one already started for it, else the oldest slot, cleared (its copy textures kept).
Record& RecordOf(Generation& g, uint64_t frameId) noexcept
{
    Record* oldest = &g.ring[0];
    for (Record& record : g.ring) {
        if (record.sequence && record.frameId == frameId) return record;
        if (record.sequence < oldest->sequence) oldest = &record;
    }
    Record& record = *oldest;
    record.sequence = ++g.sequence;
    record.frameId = frameId;
    record.call = Call{};
    record.depthCopied = record.motionCopied = record.hudlessCopied = record.uiCopied = false;
    record.depthLater = record.motionLater = record.hudlessLater = record.uiLater = Image12{};
    record.constants = false;
    return record;
}

// This frame's camera: ClipToPrevClip against the frame before's when the two are consecutive and the game did not
// reset its history.
void TakeCamera(Generation& g, const Camera& camera, uint64_t frameId, bool reset, Call& call) noexcept
{
    if (!camera.known) return;
    const bool consecutive = g.camera.known && frameId == g.cameraFrame + 1;
    if (frameId != g.cameraFrame || !g.camera.known) {
        g.cameraBefore = consecutive ? g.camera : Camera{};
        g.camera = camera;
        g.cameraFrame = frameId;
    }
    call.cameraKnown = !reset && g.cameraBefore.known && ClipToPrevClip(g.camera, g.cameraBefore, call.camera);
}

// A new generation for a chain the tap made or took (the old one, if any, goes: one per process).
Generation& Begin(Runtime runtime, HWND window, ID3D12Device* device) noexcept
{
    gGeneration = std::make_unique<Generation>();
    gGeneration->runtime = runtime;
    gGeneration->window = window;
    gGeneration->device = device;
    return *gGeneration;
}

const char* RefusalText(const char* why) noexcept { return why && *why ? why : "-"; }

// ---------------------------------------------------------------- FidelityFX swap chain
uint32_t MakeFfxSwapChain(void** context, const abi::ffx::Header* desc, bool& made) noexcept
{
    made = false;
    IDXGISwapChain4** out = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    HWND window = nullptr;
    ComPtr<IDXGISwapChain1> chain;
    bool wrap = false;
    if (desc->type == abi::ffx::kCreateSwapChainWrapDx12) {
        const auto* wrapDesc = reinterpret_cast<const abi::ffx::CreateSwapChainWrapDx12*>(desc);
        out = reinterpret_cast<IDXGISwapChain4**>(wrapDesc->swapChain);
        queue = static_cast<ID3D12CommandQueue*>(wrapDesc->gameQueue);
        wrap = true;
    } else if (desc->type == abi::ffx::kCreateSwapChainNewDx12) {
        const auto* newDesc = reinterpret_cast<const abi::ffx::CreateSwapChainNewDx12*>(desc);
        out = reinterpret_cast<IDXGISwapChain4**>(newDesc->swapChain);
        queue = static_cast<ID3D12CommandQueue*>(newDesc->gameQueue);
        if (newDesc->desc) window = static_cast<const DXGI_SWAP_CHAIN_DESC*>(newDesc->desc)->OutputWindow;
    } else {
        const auto* hwndDesc = reinterpret_cast<const abi::ffx::CreateSwapChainForHwndDx12*>(desc);
        out = reinterpret_cast<IDXGISwapChain4**>(hwndDesc->swapChain);
        queue = static_cast<ID3D12CommandQueue*>(hwndDesc->gameQueue);
        window = static_cast<HWND>(hwndDesc->hwnd);
    }
    if (!out || !queue || (wrap && !*out)) return abi::ffx::kParameter;
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) return abi::ffx::kParameter;
    if (!internal::TakeoverWanted(device.Get())) return abi::ffx::kOk;   // not made: the caller passes the call on
    // A chain the tap cannot make leaves the call to AMD's runtime (made stays false).
    const auto unmade = [](const wchar_t* step) {
        internal::Log(L"the taken-over FSR swap chain could not be made (%ls): AMD's runtime makes its own", step);
        return abi::ffx::kOk;
    };
    {
        const internal::TakingOver taking;
        if (wrap) {
            window = WindowOf(*out);   // the game's chain stays the game's (and the feed's)
        } else if (desc->type == abi::ffx::kCreateSwapChainNewDx12) {
            const auto* newDesc = reinterpret_cast<const abi::ffx::CreateSwapChainNewDx12*>(desc);
            auto* const factory = static_cast<IDXGIFactory*>(newDesc->dxgiFactory);
            ComPtr<IDXGISwapChain> created;
            if (!factory || !newDesc->desc
                || FAILED(factory->CreateSwapChain(queue, static_cast<DXGI_SWAP_CHAIN_DESC*>(newDesc->desc), &created)) || !created
                || FAILED(created.As(&chain)))
                return unmade(L"CreateSwapChain");
        } else {
            const auto* hwndDesc = reinterpret_cast<const abi::ffx::CreateSwapChainForHwndDx12*>(desc);
            ComPtr<IDXGIFactory2> factory;
            if (!hwndDesc->dxgiFactory || !hwndDesc->desc
                || FAILED(static_cast<IDXGIFactory*>(hwndDesc->dxgiFactory)->QueryInterface(IID_PPV_ARGS(&factory))) || !factory
                || FAILED(factory->CreateSwapChainForHwnd(queue, window, static_cast<const DXGI_SWAP_CHAIN_DESC1*>(hwndDesc->desc),
                    static_cast<const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*>(hwndDesc->fullscreenDesc), nullptr, &chain)) || !chain)
                return unmade(L"CreateSwapChainForHwnd");
        }
    }
    if (!wrap) {
        ComPtr<IDXGISwapChain4> chain4;
        if (FAILED(chain.As(&chain4)) || !chain4) return unmade(L"IDXGISwapChain4");
        *out = chain4.Detach();   // the game's reference, as the runtime's would be
    }
    auto taken = std::make_unique<Taken>();
    taken->kind = Kind::eFfxSwapChain;
    taken->chain = *out;
    taken->device = device;
    {
        std::lock_guard lock(gMutex);
        Begin(Runtime::eFsrFg, window, device.Get());
        gTaken.insert(taken.get());
    }
    *context = taken.release();
    gTakenCount.fetch_add(1, std::memory_order_relaxed);
    internal::Log(L"took over the game's FSR frame generation swap chain (%ls): a plain swap chain for window %p; DLSS-G generates",
        wrap ? L"wrap" : desc->type == abi::ffx::kCreateSwapChainNewDx12 ? L"new" : L"for hwnd", static_cast<void*>(window));
    made = true;
    return abi::ffx::kOk;
}

// ---------------------------------------------------------------- XeSS frame generation (the game's libxess_fg)
struct XefgApi
{
    decltype(&xefgSwapChainD3D12CreateContext) createContext = nullptr;
    decltype(&xefgSwapChainD3D12InitFromSwapChain) initFromSwapChain = nullptr;
    decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) initFromSwapChainDesc = nullptr;
    decltype(&xefgSwapChainD3D12GetSwapChainPtr) getSwapChainPtr = nullptr;
    decltype(&xefgSwapChainD3D12TagFrameResource) tagFrameResource = nullptr;
    decltype(&xefgSwapChainTagFrameConstants) tagFrameConstants = nullptr;
    decltype(&xefgSwapChainSetEnabled) setEnabled = nullptr;
    decltype(&xefgSwapChainSetPresentId) setPresentId = nullptr;
    decltype(&xefgSwapChainGetLastPresentStatus) getLastPresentStatus = nullptr;
    decltype(&xefgSwapChainSetLatencyReduction) setLatencyReduction = nullptr;
    decltype(&xefgSwapChainSetLoggingCallback) setLoggingCallback = nullptr;
    decltype(&xefgSwapChainGetProperties) getProperties = nullptr;
    decltype(&xefgSwapChainD3D12GetProperties) d3d12GetProperties = nullptr;
    decltype(&xefgSwapChainD3D12GetInitializationParameters) getInitializationParameters = nullptr;
    decltype(&xefgSwapChainSetNumInterpolatedFrames) setNumInterpolatedFrames = nullptr;
    decltype(&xefgSwapChainSetUiCompositionState) setUiCompositionState = nullptr;
    decltype(&xefgSwapChainD3D12BuildPipelines) buildPipelines = nullptr;
    decltype(&xefgSwapChainD3D12SetDescriptorHeap) setDescriptorHeap = nullptr;
    decltype(&xefgSwapChainD3D12UpdateExternalHeapOnResize) updateExternalHeapOnResize = nullptr;
    decltype(&xefgSwapChainSetSceneChangeThreshold) setSceneChangeThreshold = nullptr;
    decltype(&xefgSwapChainGetPipelineBuildStatus) getPipelineBuildStatus = nullptr;
    decltype(&xefgSwapChainEnableDebugFeature) enableDebugFeature = nullptr;
    decltype(&xefgSwapChainDestroy) destroy = nullptr;
};
XefgApi gXefg{};
bool gXefgHooked = false;
constexpr xefg_swapchain_result_t kXefgOk = XEFG_SWAPCHAIN_RESULT_SUCCESS;

Taken* TakenXefg(xefg_swapchain_handle_t handle) noexcept
{
    Taken* const taken = Find(handle);
    return taken && taken->kind == Kind::eXefg ? taken : nullptr;
}

xefg_swapchain_result_t XefgCreateContext(ID3D12Device* device, xefg_swapchain_handle_t* output)
{
    if (!gXefg.createContext) return XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (!device || !output || internal::Inside()) return gXefg.createContext(device, output);
    const internal::Nest nest;
    if (!internal::TakeoverWanted(device)) return gXefg.createContext(device, output);
    try {
        auto taken = std::make_unique<Taken>();
        taken->kind = Kind::eXefg;
        taken->device = device;
        {
            std::lock_guard lock(gMutex);
            gTaken.insert(taken.get());
        }
        *output = reinterpret_cast<xefg_swapchain_handle_t>(taken.release());
        gTakenCount.fetch_add(1, std::memory_order_relaxed);
        internal::Log(L"took over the game's XeSS frame generation context: its swap chain will be a plain one; DLSS-G generates");
        return kXefgOk;
    } catch (...) { return XEFG_SWAPCHAIN_RESULT_ERROR_DEVICE_OUT_OF_MEMORY; }
}

// The generation of a taken XeFG handle after its Init (gMutex held).
Generation* XefgGeneration(Taken& taken) noexcept
{
    return gGeneration && gGeneration->runtime == Runtime::eXefg && taken.chain && gGeneration->window == WindowOf(taken.chain)
        ? gGeneration.get() : nullptr;
}

xefg_swapchain_result_t XefgStart(Taken& taken, IDXGISwapChain* chain, const xefg_swapchain_d3d12_init_params_t* init) noexcept
{
    const HWND window = WindowOf(chain);
    std::lock_guard lock(gMutex);
    if (taken.chain && taken.owned) taken.chain->Release();
    taken.chain = chain;
    taken.owned = true;
    Generation& g = Begin(Runtime::eXefg, window, taken.device.Get());
    if (init) {
        g.init = *init;
        g.init.pApplicationSwapChain = nullptr;
        g.xefgFlags = init->initFlags;
        g.uiMode = uint32_t(init->uiMode);
    }
    internal::Log(L"XeSS frame generation taken over on window %p (flags 0x%x, interface mode %u)", static_cast<void*>(window),
        g.xefgFlags, g.uiMode);
    return kXefgOk;
}

xefg_swapchain_result_t XefgInitFromSwapChain(xefg_swapchain_handle_t handle, ID3D12CommandQueue* queue,
    const xefg_swapchain_d3d12_init_params_t* init)
{
    Taken* taken = nullptr;
    {
        std::lock_guard lock(gMutex);
        taken = TakenXefg(handle);
    }
    if (!taken) return gXefg.initFromSwapChain ? gXefg.initFromSwapChain(handle, queue, init) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (!init || !init->pApplicationSwapChain) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    init->pApplicationSwapChain->AddRef();
    return XefgStart(*taken, init->pApplicationSwapChain, init);
}

xefg_swapchain_result_t XefgInitFromSwapChainDesc(xefg_swapchain_handle_t handle, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, ID3D12CommandQueue* queue, IDXGIFactory2* factory,
    const xefg_swapchain_d3d12_init_params_t* init)
{
    Taken* taken = nullptr;
    {
        std::lock_guard lock(gMutex);
        taken = TakenXefg(handle);
    }
    if (!taken) {
        if (!gXefg.initFromSwapChainDesc) return XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
        // XeFG's own swap chain: the feed leaves it alone.
        const internal::FrameGenerationCreate inside;
        return gXefg.initFromSwapChainDesc(handle, window, desc, fullscreen, queue, factory, init);
    }
    if (!desc || !queue || !factory) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    ComPtr<IDXGISwapChain1> chain;
    {
        const internal::TakingOver taking;
        if (FAILED(factory->CreateSwapChainForHwnd(queue, window, desc, fullscreen, nullptr, &chain)) || !chain)
            return XEFG_SWAPCHAIN_RESULT_ERROR_DXGI_INVALID_CALL;
    }
    return XefgStart(*taken, chain.Detach(), init);
}

xefg_swapchain_result_t XefgGetSwapChainPtr(xefg_swapchain_handle_t handle, REFIID iid, void** output)
{
    IDXGISwapChain* chain = nullptr;
    {
        std::lock_guard lock(gMutex);
        if (Taken* taken = TakenXefg(handle)) {
            chain = taken->chain;
            if (!chain) return XEFG_SWAPCHAIN_RESULT_ERROR_WRONG_CALL_ORDER;
            chain->AddRef();
        }
    }
    if (!chain) return gXefg.getSwapChainPtr ? gXefg.getSwapChainPtr(handle, iid, output) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    const HRESULT hr = output ? chain->QueryInterface(iid, output) : E_POINTER;
    chain->Release();
    return SUCCEEDED(hr) ? kXefgOk : XEFG_SWAPCHAIN_RESULT_ERROR_HRESULT_FAILURE;
}

xefg_swapchain_result_t XefgTagFrameResource(xefg_swapchain_handle_t handle, ID3D12CommandList* list, uint32_t presentId,
    const xefg_swapchain_d3d12_resource_data_t* data)
{
    std::lock_guard lock(gMutex);
    Taken* const taken = TakenXefg(handle);
    if (!taken) return gXefg.tagFrameResource ? gXefg.tagFrameResource(handle, list, presentId, data) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    Generation* const g = XefgGeneration(*taken);
    if (!data || !g) return g ? XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT : XEFG_SWAPCHAIN_RESULT_ERROR_WRONG_CALL_ORDER;
    if (!data->pResource || data->type == XEFG_SWAPCHAIN_RES_BACKBUFFER) return kXefgOk;
    try {
        Record& record = RecordOf(*g, presentId);
        Image12 image;
        image.resource = data->pResource;
        image.state = uint32_t(data->incomingState);
        image.x = data->resourceBase.x;
        image.y = data->resourceBase.y;
        image.width = data->resourceSize.x;
        image.height = data->resourceSize.y;
        if (!image.width || !image.height) {
            const D3D12_RESOURCE_DESC desc = data->pResource->GetDesc();
            image.width = uint32_t(desc.Width) - image.x;
            image.height = desc.Height - image.y;
        }
        ComPtr<ID3D12GraphicsCommandList> graphics;
        const bool now = data->validity == XEFG_SWAPCHAIN_RV_ONLY_NOW && list && SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&graphics)));
        switch (data->type) {
        case XEFG_SWAPCHAIN_RES_DEPTH:
            record.call.depth = image;
            if (now) record.depthCopied = CopyInto(*g, graphics.Get(), image, true, record.depth);
            else record.depthLater = image;
            break;
        case XEFG_SWAPCHAIN_RES_MOTION_VECTOR:
            record.call.motion = image;
            if (now) record.motionCopied = CopyInto(*g, graphics.Get(), image, false, record.motion);
            else record.motionLater = image;
            break;
        case XEFG_SWAPCHAIN_RES_HUDLESS_COLOR:
            if (now) record.hudlessCopied = CopyInto(*g, graphics.Get(), image, false, record.hudless);
            else record.hudlessLater = image;
            break;
        case XEFG_SWAPCHAIN_RES_UI:
            if (now) record.uiCopied = CopyInto(*g, graphics.Get(), image, false, record.ui);
            else record.uiLater = image;
            break;
        default:
            break;
        }
        internal::Count(Runtime::eXefg);
    } catch (...) {}
    return kXefgOk;
}

xefg_swapchain_result_t XefgTagFrameConstants(xefg_swapchain_handle_t handle, uint32_t presentId, const xefg_swapchain_frame_constant_data_t* constants)
{
    std::lock_guard lock(gMutex);
    Taken* const taken = TakenXefg(handle);
    if (!taken) return gXefg.tagFrameConstants ? gXefg.tagFrameConstants(handle, presentId, constants) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    Generation* const g = XefgGeneration(*taken);
    if (!constants || !g) return g ? XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT : XEFG_SWAPCHAIN_RESULT_ERROR_WRONG_CALL_ORDER;
    Record& record = RecordOf(*g, presentId);
    Call& call = record.call;
    call.runtime = Runtime::eXefg;
    call.frameId = presentId;
    call.jitterX = constants->jitterOffsetX;
    call.jitterY = constants->jitterOffsetY;
    call.reset = constants->resetHistory != 0;
    call.frameTimeMs = constants->frameRenderTime;
    call.flagsKnown = true;
    call.inverted = (g->xefgFlags & XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH) != 0;
    call.displayMotion = (g->xefgFlags & XEFG_SWAPCHAIN_INIT_FLAG_HIGH_RES_MV) != 0;
    call.jitteredMotion = (g->xefgFlags & XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV) != 0;
    // XeFG's vectors: pixels times the scale, or NDC times the scale (USE_NDC_VELOCITY); the size is the tagged one's.
    float scaleX = constants->motionVectorScaleX, scaleY = constants->motionVectorScaleY;
    if (g->xefgFlags & XEFG_SWAPCHAIN_INIT_FLAG_USE_NDC_VELOCITY)
        XessPixelScale(scaleX, scaleY, true, call.motion.width, call.motion.height, scaleX, scaleY);
    call.motionScaleX = UsableScale(scaleX, scaleY) ? scaleX : 1.0f;
    call.motionScaleY = UsableScale(scaleX, scaleY) ? scaleY : 1.0f;
    Camera camera;
    if (CameraFromMatrices(constants->viewMatrix, constants->projectionMatrix, camera)) TakeCamera(*g, camera, presentId, call.reset, call);
    record.constants = true;
    return kXefgOk;
}

xefg_swapchain_result_t XefgSetEnabled(xefg_swapchain_handle_t handle, uint32_t enabled)
{
    std::lock_guard lock(gMutex);
    Taken* const taken = TakenXefg(handle);
    if (!taken) return gXefg.setEnabled ? gXefg.setEnabled(handle, enabled) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (Generation* const g = XefgGeneration(*taken)) {
        if (g->enabled != (enabled != 0))
            internal::Log(L"the game switched its XeSS frame generation %ls: DLSS-G follows", enabled ? L"on" : L"off");
        g->enabled = enabled != 0;
    }
    return kXefgOk;
}

xefg_swapchain_result_t XefgSetPresentId(xefg_swapchain_handle_t handle, uint32_t presentId)
{
    std::lock_guard lock(gMutex);
    Taken* const taken = TakenXefg(handle);
    if (!taken) return gXefg.setPresentId ? gXefg.setPresentId(handle, presentId) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (Generation* const g = XefgGeneration(*taken)) {
        g->presentId = presentId;
        g->presentIdKnown = true;
    }
    return kXefgOk;
}

xefg_swapchain_result_t XefgGetLastPresentStatus(xefg_swapchain_handle_t handle, xefg_swapchain_present_status_t* status)
{
    std::lock_guard lock(gMutex);
    Taken* const taken = TakenXefg(handle);
    if (!taken) return gXefg.getLastPresentStatus ? gXefg.getLastPresentStatus(handle, status) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (!status) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    const Generation* const g = XefgGeneration(*taken);
    *status = xefg_swapchain_present_status_t{};
    status->framesPresented = g && g->enabled ? 2 : 1;
    status->frameGenResult = kXefgOk;
    status->isFrameGenEnabled = g && g->enabled ? 1 : 0;
    return kXefgOk;
}

xefg_swapchain_result_t XefgGetProperties(xefg_swapchain_handle_t handle, xefg_swapchain_properties_t* properties)
{
    bool ours = false;
    {
        std::lock_guard lock(gMutex);
        ours = TakenXefg(handle) != nullptr;
    }
    if (!ours) return gXefg.getProperties ? gXefg.getProperties(handle, properties) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (!properties) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    *properties = xefg_swapchain_properties_t{};
    properties->maxSupportedInterpolations = 1;
    return kXefgOk;
}

xefg_swapchain_result_t XefgD3D12GetProperties(xefg_swapchain_handle_t handle, const xefg_swapchain_d3d12_init_params_t* init, uint32_t width,
    uint32_t height, DXGI_FORMAT format, xefg_swapchain_properties_t* properties)
{
    bool ours = false;
    {
        std::lock_guard lock(gMutex);
        ours = TakenXefg(handle) != nullptr;
    }
    if (!ours)
        return gXefg.d3d12GetProperties ? gXefg.d3d12GetProperties(handle, init, width, height, format, properties)
                                        : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (!properties) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    *properties = xefg_swapchain_properties_t{};
    properties->maxSupportedInterpolations = 1;
    return kXefgOk;
}

xefg_swapchain_result_t XefgGetInitializationParameters(xefg_swapchain_handle_t handle, xefg_swapchain_d3d12_init_params_t* params)
{
    std::lock_guard lock(gMutex);
    Taken* const taken = TakenXefg(handle);
    if (!taken)
        return gXefg.getInitializationParameters ? gXefg.getInitializationParameters(handle, params) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    const Generation* const g = XefgGeneration(*taken);
    if (!params || !g) return g ? XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT : XEFG_SWAPCHAIN_RESULT_ERROR_WRONG_CALL_ORDER;
    *params = g->init;
    params->pApplicationSwapChain = taken->chain;
    return kXefgOk;
}

// Calls that only configure XeFG's own work: answered with success on a taken handle.
bool Ours(xefg_swapchain_handle_t handle) noexcept
{
    std::lock_guard lock(gMutex);
    return TakenXefg(handle) != nullptr;
}
xefg_swapchain_result_t XefgSetLatencyReduction(xefg_swapchain_handle_t handle, void* latency)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.setLatencyReduction ? gXefg.setLatencyReduction(handle, latency) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgSetLoggingCallback(xefg_swapchain_handle_t handle, xefg_swapchain_logging_level_t level,
    xefg_swapchain_app_log_callback_t callback, void* user)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.setLoggingCallback ? gXefg.setLoggingCallback(handle, level, callback, user) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgSetNumInterpolatedFrames(xefg_swapchain_handle_t handle, uint32_t count)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.setNumInterpolatedFrames ? gXefg.setNumInterpolatedFrames(handle, count) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgSetUiCompositionState(xefg_swapchain_handle_t handle, xefg_swapchain_ui_composition_state_t state)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.setUiCompositionState ? gXefg.setUiCompositionState(handle, state) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgBuildPipelines(xefg_swapchain_handle_t handle, ID3D12PipelineLibrary* library, uint8_t blocking, uint32_t flags)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.buildPipelines ? gXefg.buildPipelines(handle, library, blocking, flags) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgSetDescriptorHeap(xefg_swapchain_handle_t handle, ID3D12DescriptorHeap* heap, uint32_t offset)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.setDescriptorHeap ? gXefg.setDescriptorHeap(handle, heap, offset) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgUpdateExternalHeapOnResize(xefg_swapchain_handle_t handle, ID3D12Heap* buffers, uint64_t bufferOffset,
    ID3D12Heap* textures, uint64_t textureOffset)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.updateExternalHeapOnResize ? gXefg.updateExternalHeapOnResize(handle, buffers, bufferOffset, textures, textureOffset)
                                            : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgSetSceneChangeThreshold(xefg_swapchain_handle_t handle, float threshold)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.setSceneChangeThreshold ? gXefg.setSceneChangeThreshold(handle, threshold) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgGetPipelineBuildStatus(xefg_swapchain_handle_t handle)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.getPipelineBuildStatus ? gXefg.getPipelineBuildStatus(handle) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgEnableDebugFeature(xefg_swapchain_handle_t handle, xefg_swapchain_debug_feature_t feature, uint32_t enable, void* argument)
{
    if (Ours(handle)) return kXefgOk;
    return gXefg.enableDebugFeature ? gXefg.enableDebugFeature(handle, feature, enable, argument) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
}
xefg_swapchain_result_t XefgDestroy(xefg_swapchain_handle_t handle)
{
    Taken* taken = nullptr;
    IDXGISwapChain* release = nullptr;
    {
        std::lock_guard lock(gMutex);
        taken = TakenXefg(handle);
        if (taken) {
            gTaken.erase(taken);
            if (XefgGeneration(*taken)) gGeneration.reset();
            if (taken->owned) release = taken->chain;
        }
    }
    if (!taken) return gXefg.destroy ? gXefg.destroy(handle) : XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED;
    if (release) release->Release();
    delete taken;
    internal::Log(L"the game destroyed its taken-over XeSS frame generation context");
    return kXefgOk;
}
}

// ---------------------------------------------------------------- internal
namespace internal
{
bool TakeoverWanted(ID3D12Device* device) noexcept
{
    const TakeoverQuery query = gQuery.load(std::memory_order_acquire);
    const char* why = "no_feed";
    const bool wanted = query && device && query(device, why);
    if (!wanted) {
        const char* const last = gWhy.exchange(why ? why : "", std::memory_order_relaxed);
        if (!last || !why || std::strcmp(last, why))
            Log(L"the game's frame generation is not taken over (%hs): its own runtime runs it, and the feed stays off its chain",
                RefusalText(why));
    } else gWhy.store("", std::memory_order_relaxed);
    return wanted;
}

void FgStatus(uint32_t& takenOver, const char*& why) noexcept
{
    takenOver = gTakenCount.load(std::memory_order_relaxed);
    why = gWhy.load(std::memory_order_relaxed);
}

bool TakenFfx(void* context) noexcept
{
    std::lock_guard lock(gMutex);
    const Taken* const taken = Find(context);
    return taken && (taken->kind == Kind::eFfxSwapChain || taken->kind == Kind::eFfxGeneration);
}

bool CreateFfx(void** context, abi::ffx::Header* desc, uint32_t& result) noexcept
{
    if (!context || !desc) return false;
    try {
        const abi::ffx::Header* swapChain = FindFfx(desc, abi::ffx::kCreateSwapChainForHwndDx12);
        if (!swapChain) swapChain = FindFfx(desc, abi::ffx::kCreateSwapChainNewDx12);
        if (!swapChain) swapChain = FindFfx(desc, abi::ffx::kCreateSwapChainWrapDx12);
        if (swapChain) {
            bool made = false;
            const uint32_t code = MakeFfxSwapChain(context, swapChain, made);
            if (made || code != abi::ffx::kOk) {
                result = code;
                return true;
            }
            return false;   // not wanted: AMD's runtime makes it
        }
        const auto* generation = reinterpret_cast<const abi::ffx::CreateFrameGeneration*>(FindFfx(desc, abi::ffx::kCreateFrameGeneration));
        if (!generation) return false;
        std::lock_guard lock(gMutex);
        if (!gGeneration || gGeneration->runtime != Runtime::eFsrFg) return false;   // AMD's own swap chain: its context too
        auto taken = std::make_unique<Taken>();
        taken->kind = Kind::eFfxGeneration;
        taken->device = gGeneration->device;
        gGeneration->flags = generation->flags;
        gGeneration->flagsKnown = true;
        gGeneration->displayWidth = generation->displaySize.width;
        gGeneration->displayHeight = generation->displaySize.height;
        gTaken.insert(taken.get());
        *context = taken.release();
        result = abi::ffx::kOk;
        Log(L"took over the game's FSR frame generation context (flags 0x%x, display %ux%u)", generation->flags,
            generation->displaySize.width, generation->displaySize.height);
        return true;
    } catch (...) {
        result = abi::ffx::kError;
        return true;
    }
}

uint32_t DestroyFfx(void** context) noexcept
{
    Taken* taken = nullptr;
    {
        std::lock_guard lock(gMutex);
        taken = Find(*context);
        if (!taken) return abi::ffx::kParameter;
        gTaken.erase(taken);
        // The swap chain context going ends the generation (the game lets its chain go itself).
        if (taken->kind == Kind::eFfxSwapChain && gGeneration && gGeneration->runtime == Runtime::eFsrFg) gGeneration.reset();
        if (taken->kind == Kind::eFfxGeneration && gGeneration) gGeneration->enabled = false;
    }
    Log(L"the game destroyed its taken-over FSR frame generation %ls context", taken->kind == Kind::eFfxSwapChain ? L"swap chain" : L"generation");
    delete taken;
    *context = nullptr;
    return abi::ffx::kOk;
}

uint32_t ConfigureFfx(void* context, const abi::ffx::Header* desc) noexcept
{
    if (!desc) return abi::ffx::kParameter;
    std::lock_guard lock(gMutex);
    if (!Find(context)) return abi::ffx::kParameter;
    Generation* const g = gGeneration && gGeneration->runtime == Runtime::eFsrFg ? gGeneration.get() : nullptr;
    switch (desc->type) {
    case abi::ffx::kConfigureFrameGeneration: {
        const auto* fg = reinterpret_cast<const abi::ffx::ConfigureFrameGeneration*>(desc);
        if (!g) return abi::ffx::kOk;
        if (g->enabled != fg->frameGenerationEnabled)
            Log(L"the game switched its FSR frame generation %ls: DLSS-G follows", fg->frameGenerationEnabled ? L"on" : L"off");
        g->enabled = fg->frameGenerationEnabled;
        g->callback = fg->presentCallback;
        g->callbackContext = fg->presentCallbackUserContext;
        uint32_t state = 0;
        g->hudless = fg->hudlessColor.resource && FfxState(fg->hudlessColor.state, state) ? static_cast<ID3D12Resource*>(fg->hudlessColor.resource) : nullptr;
        g->hudlessState = state;
        return abi::ffx::kOk;
    }
    case abi::ffx::kConfigureSwapChainUiDx12: {
        const auto* ui = reinterpret_cast<const abi::ffx::ConfigureSwapChainUiDx12*>(desc);
        if (!g) return abi::ffx::kOk;
        uint32_t state = 0;
        g->ui = ui->uiResource.resource && FfxState(ui->uiResource.state, state) ? static_cast<ID3D12Resource*>(ui->uiResource.resource) : nullptr;
        g->uiState = state;
        g->premultiplied = (ui->flags & abi::ffx::kUiPremultipliedAlpha) != 0;
        return abi::ffx::kOk;
    }
    case abi::ffx::kConfigureFrameGenerationKeyValue:
    case abi::ffx::kConfigureSwapChainKeyValueDx12:
    case abi::ffx::kConfigureFrameGenerationDistortion:
        return abi::ffx::kOk;
    default:
        return abi::ffx::kUnknownDescType;
    }
}

uint32_t QueryFfx(void* context, abi::ffx::Header* desc) noexcept
{
    if (!desc) return abi::ffx::kParameter;
    {
        std::lock_guard lock(gMutex);
        if (!Find(context)) return abi::ffx::kParameter;
    }
    switch (desc->type) {
    case abi::ffx::kQueryFrameGenerationMemory:
    case abi::ffx::kQuerySwapChainMemoryDx12: {
        auto* query = reinterpret_cast<abi::ffx::QueryMemory*>(desc);
        if (query->usage) *query->usage = abi::ffx::MemoryUsage{};
        return abi::ffx::kOk;
    }
    case abi::ffx::kQuerySwapChainCommandListDx12: {
        auto* query = reinterpret_cast<abi::ffx::QuerySwapChainCommandListDx12*>(desc);
        if (query->commandList) *query->commandList = nullptr;
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) Log(L"the game asked the taken-over FSR swap chain for its frame generation list: none (DLSS-G generates)");
        return abi::ffx::kError;
    }
    case abi::ffx::kQuerySwapChainTextureDx12:
        return abi::ffx::kError;
    default:
        return abi::ffx::kUnknownDescType;
    }
}

uint32_t DispatchFfx(void* context, const abi::ffx::Header* desc) noexcept
{
    if (!desc) return abi::ffx::kParameter;
    std::lock_guard lock(gMutex);
    if (!Find(context)) return abi::ffx::kParameter;
    switch (desc->type) {
    case abi::ffx::kDispatchFrameGenerationPrepare: {
        Generation* const g = gGeneration && gGeneration->runtime == Runtime::eFsrFg ? gGeneration.get() : nullptr;
        if (!g) return abi::ffx::kOk;
        try {
            const auto* prepare = reinterpret_cast<const abi::ffx::DispatchFrameGenerationPrepare*>(desc);
            auto* const list = static_cast<ID3D12GraphicsCommandList*>(prepare->commandList);
            uint32_t depthState = 0, motionState = 0;
            if (!list || !prepare->depth.resource || !prepare->motionVectors.resource || !FfxState(prepare->depth.state, depthState)
                || !FfxState(prepare->motionVectors.state, motionState)) {
                CountRefused();
                return abi::ffx::kOk;
            }
            Record& record = RecordOf(*g, prepare->frameId);
            Call& call = record.call;
            call.runtime = Runtime::eFsrFg;
            call.frameId = prepare->frameId;
            call.flagsKnown = g->flagsKnown;
            call.displayMotion = g->flagsKnown && (g->flags & abi::ffx::kDisplayResolutionMv);
            call.inverted = (g->flags & abi::ffx::kDepthInverted) != 0;
            call.infinite = (g->flags & abi::ffx::kDepthInfinite) != 0;
            call.hdr = (g->flags & abi::ffx::kFrameGenerationHdr) != 0;
            call.jitteredMotion = (g->flags & abi::ffx::kJitteredMv) != 0;
            const uint32_t renderWidth = prepare->renderSize.width, renderHeight = prepare->renderSize.height;
            auto* const motion = static_cast<ID3D12Resource*>(prepare->motionVectors.resource);
            const D3D12_RESOURCE_DESC motionDesc = motion->GetDesc();
            const Extent extent = MotionExtent(call.displayMotion, renderWidth, renderHeight, g->displayWidth, g->displayHeight,
                uint32_t(motionDesc.Width), motionDesc.Height);
            call.depth = Image12{static_cast<ID3D12Resource*>(prepare->depth.resource), depthState, 0, 0, renderWidth, renderHeight};
            call.motion = Image12{motion, motionState, 0, 0, extent.width, extent.height};
            call.jitterX = prepare->jitterOffset.x;
            call.jitterY = prepare->jitterOffset.y;
            call.motionScaleX = UsableScale(prepare->motionVectorScale.x, prepare->motionVectorScale.y) ? prepare->motionVectorScale.x : 1.0f;
            call.motionScaleY = UsableScale(prepare->motionVectorScale.x, prepare->motionVectorScale.y) ? prepare->motionVectorScale.y : 1.0f;
            call.frameTimeMs = prepare->frameTimeDelta;
            call.cameraNear = prepare->cameraNear;
            call.cameraFar = prepare->cameraFar;
            call.cameraFovY = prepare->cameraFovAngleVertical;
            // A camera from its place and axes (newer SDKs chain them on the prepare).
            if (const auto* info = reinterpret_cast<const abi::ffx::DispatchFrameGenerationPrepareCamera*>(
                    FindFfx(desc, abi::ffx::kDispatchFrameGenerationPrepareCamera))) {
                Camera camera;
                const float aspect = renderHeight ? float(renderWidth) / float(renderHeight) : 0.0f;
                if (CameraFromAxes(info->cameraPosition, info->cameraUp, info->cameraRight, info->cameraForward, prepare->cameraFovAngleVertical,
                        aspect, prepare->cameraNear, prepare->cameraFar, call.inverted, call.infinite, camera))
                    TakeCamera(*g, camera, prepare->frameId, false, call);
            }
            record.depthCopied = CopyInto(*g, list, call.depth, true, record.depth);
            record.motionCopied = CopyInto(*g, list, call.motion, false, record.motion);
            Count(Runtime::eFsrFg);
        } catch (...) {}
        return abi::ffx::kOk;
    }
    case abi::ffx::kDispatchFrameGeneration:
    case abi::ffx::kDispatchSwapChainWaitDx12:
        return abi::ffx::kOk;
    default:
        return abi::ffx::kUnknownDescType;
    }
}

void HookXefg(HMODULE module) noexcept
{
    if (gXefgHooked) return;   // the game's one copy
    gXefgHooked = true;
    int placed = 0;
    const auto hook = [&](const char* name, void* detour, auto& original) {
        if (HookExport(module, name, detour, reinterpret_cast<void**>(&original))) ++placed;
    };
    hook("xefgSwapChainD3D12CreateContext", reinterpret_cast<void*>(&XefgCreateContext), gXefg.createContext);
    hook("xefgSwapChainD3D12InitFromSwapChain", reinterpret_cast<void*>(&XefgInitFromSwapChain), gXefg.initFromSwapChain);
    hook("xefgSwapChainD3D12InitFromSwapChainDesc", reinterpret_cast<void*>(&XefgInitFromSwapChainDesc), gXefg.initFromSwapChainDesc);
    hook("xefgSwapChainD3D12GetSwapChainPtr", reinterpret_cast<void*>(&XefgGetSwapChainPtr), gXefg.getSwapChainPtr);
    hook("xefgSwapChainD3D12TagFrameResource", reinterpret_cast<void*>(&XefgTagFrameResource), gXefg.tagFrameResource);
    hook("xefgSwapChainTagFrameConstants", reinterpret_cast<void*>(&XefgTagFrameConstants), gXefg.tagFrameConstants);
    hook("xefgSwapChainSetEnabled", reinterpret_cast<void*>(&XefgSetEnabled), gXefg.setEnabled);
    hook("xefgSwapChainSetPresentId", reinterpret_cast<void*>(&XefgSetPresentId), gXefg.setPresentId);
    hook("xefgSwapChainGetLastPresentStatus", reinterpret_cast<void*>(&XefgGetLastPresentStatus), gXefg.getLastPresentStatus);
    hook("xefgSwapChainSetLatencyReduction", reinterpret_cast<void*>(&XefgSetLatencyReduction), gXefg.setLatencyReduction);
    hook("xefgSwapChainSetLoggingCallback", reinterpret_cast<void*>(&XefgSetLoggingCallback), gXefg.setLoggingCallback);
    hook("xefgSwapChainGetProperties", reinterpret_cast<void*>(&XefgGetProperties), gXefg.getProperties);
    hook("xefgSwapChainD3D12GetProperties", reinterpret_cast<void*>(&XefgD3D12GetProperties), gXefg.d3d12GetProperties);
    hook("xefgSwapChainD3D12GetInitializationParameters", reinterpret_cast<void*>(&XefgGetInitializationParameters),
        gXefg.getInitializationParameters);
    hook("xefgSwapChainSetNumInterpolatedFrames", reinterpret_cast<void*>(&XefgSetNumInterpolatedFrames), gXefg.setNumInterpolatedFrames);
    hook("xefgSwapChainSetUiCompositionState", reinterpret_cast<void*>(&XefgSetUiCompositionState), gXefg.setUiCompositionState);
    hook("xefgSwapChainD3D12BuildPipelines", reinterpret_cast<void*>(&XefgBuildPipelines), gXefg.buildPipelines);
    hook("xefgSwapChainD3D12SetDescriptorHeap", reinterpret_cast<void*>(&XefgSetDescriptorHeap), gXefg.setDescriptorHeap);
    hook("xefgSwapChainD3D12UpdateExternalHeapOnResize", reinterpret_cast<void*>(&XefgUpdateExternalHeapOnResize),
        gXefg.updateExternalHeapOnResize);
    hook("xefgSwapChainSetSceneChangeThreshold", reinterpret_cast<void*>(&XefgSetSceneChangeThreshold), gXefg.setSceneChangeThreshold);
    hook("xefgSwapChainGetPipelineBuildStatus", reinterpret_cast<void*>(&XefgGetPipelineBuildStatus), gXefg.getPipelineBuildStatus);
    hook("xefgSwapChainEnableDebugFeature", reinterpret_cast<void*>(&XefgEnableDebugFeature), gXefg.enableDebugFeature);
    hook("xefgSwapChainDestroy", reinterpret_cast<void*>(&XefgDestroy), gXefg.destroy);
    Log(L"hooked XeSS frame generation: %d entry points (taken over when the feed wants it)", placed);
}
}

// ---------------------------------------------------------------- public
void SetTakeoverQuery(TakeoverQuery query) noexcept { gQuery.store(query, std::memory_order_release); }

Runtime TakenOver(IDXGISwapChain* chain) noexcept
{
    const HWND window = WindowOf(chain);
    std::lock_guard lock(gMutex);
    return window && gGeneration && gGeneration->window == window ? gGeneration->runtime : Runtime::eNone;
}

bool Present(IDXGISwapChain* chain, ID3D12GraphicsCommandList* list, FgFrame& out) noexcept
{
    out = FgFrame{};
    const HWND window = WindowOf(chain);
    try {
        std::lock_guard lock(gMutex);
        if (!window || !gGeneration || gGeneration->window != window) return false;
        Generation& g = *gGeneration;
        ++g.presents;
        std::erase_if(g.retired, [&](const auto& entry) { return g.presents - entry.first > kRetireAfter; });
        out.runtime = g.runtime;
        out.enabled = g.enabled;
        // The newest record handed over since the last present (XeFG: the one of the present id it was told, if any).
        Record* record = nullptr;
        for (Record& candidate : g.ring) {
            if (!candidate.sequence || candidate.sequence <= g.consumed) continue;
            if (g.runtime == Runtime::eXefg && g.presentIdKnown && candidate.frameId == g.presentId) { record = &candidate; break; }
            if (!record || candidate.sequence > record->sequence) record = &candidate;
        }
        if (record) {
            g.consumed = (std::max)(g.consumed, record->sequence);
            if (record->depthLater.resource) record->depthCopied = CopyInto(g, list, record->depthLater, true, record->depth);
            if (record->motionLater.resource) record->motionCopied = CopyInto(g, list, record->motionLater, false, record->motion);
            record->depthLater = record->motionLater = Image12{};
            out.call = record->call;
            out.inputs = record->depthCopied && record->motionCopied && record->depth.texture && record->motion.texture;
            if (out.inputs) {
                out.depth = record->depth.texture.Get();
                out.depthFormat = record->depth.format;
                out.depthWidth = record->call.depth.width;
                out.depthHeight = record->call.depth.height;
                out.motion = record->motion.texture.Get();
                out.motionFormat = record->motion.format;
                out.motionWidth = record->call.motion.width;
                out.motionHeight = record->call.motion.height;
            }
            if (record->hudlessCopied && record->hudless.texture) {
                out.hudless = record->hudless.texture.Get();
                out.hudlessState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            } else if (record->hudlessLater.resource) {
                out.hudless = record->hudlessLater.resource;
                out.hudlessState = record->hudlessLater.state;
            }
            if (record->uiCopied && record->ui.texture) {
                out.ui.texture = record->ui.texture.Get();
                out.ui.textureState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            } else if (record->uiLater.resource) {
                out.ui.texture = record->uiLater.resource;
                out.ui.textureState = record->uiLater.state;
            }
        }
        if (g.runtime == Runtime::eFsrFg) {
            out.hudless = g.hudless;
            out.hudlessState = g.hudlessState;
            out.ui.texture = g.ui;
            out.ui.textureState = g.uiState;
            out.ui.premultiplied = g.premultiplied;
            out.ui.callback = g.callback;
            out.ui.callbackContext = g.callbackContext;
            out.ui.device = g.device.Get();
        } else if (g.runtime == Runtime::eXefg) {
            // XeFG's interface texture is put over the frame only in the modes where the back buffer lacks it.
            const bool overFrame = g.uiMode == XEFG_SWAPCHAIN_UI_MODE_HUDLESS_UITEXTURE;
            if (!overFrame) out.ui.texture = nullptr;
            out.ui.premultiplied = true;
        }
        return true;
    } catch (...) { return false; }
}
}
