// SceneFeed live, the layer view (layer_view.h).
//
// One triangle over the back buffer. Its pixel shader reads the generator's depth and motion vectors (point reads at
// the texel under each pixel), the frame as it was before the view (a copy made first, in the same list), and the copy
// of the frame before, and writes the view with an alpha the pipeline blends with (the grid opaque, a single view at
// the menu's opacity over the frame it describes). The two copies take turns: the one written this frame is the next
// frame's "frame before".
//
// Descriptors live in one block per recording slot of the caller, rewritten only when that slot records again (its
// earlier list has finished by then). A pipeline or texture replaced (another back buffer format or size) is kept a
// few records longer, for a list that may still be in flight.
#include "layer_view.h"
#include "single_module.h"
#include "scene_feed_dxbc/view.h"
#include <wrl/client.h>
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace scene_feed::layer_view
{
namespace
{
constexpr uint32_t kTable = 4;          // per slot: depth, motion, the frame now, the frame before
constexpr uint32_t kConstants = 8;      // ViewConstants in 32-bit values
// Where the frame copies rest between records, and how the pass reads them (the composer's outputs rest in the first
// too, live::FeedFrame).
constexpr D3D12_RESOURCE_STATES kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kRead =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
// An object replaced while a list may still use it is let go this many records later.
constexpr uint64_t kRetireRecords = kSlots + 2;
// The view's flags (ViewConstants::flags; the shader's names).
constexpr uint32_t kHasDepth = 1u, kSceneDepth = 2u, kReversedKnown = 4u, kReversed = 8u, kHasMotion = 16u, kHistory = 32u;

struct ViewConstants
{
    float outWidth, outHeight, feedWidth, feedHeight;
    uint32_t mode, flags, encoding;
    float opacity;
};
static_assert(sizeof(ViewConstants) == kConstants * 4);

struct Retired
{
    ComPtr<IUnknown> object;
    uint64_t until = 0;
};

struct View
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    DXGI_FORMAT pipelineFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12DescriptorHeap> views, targets;
    UINT viewSize = 0, targetSize = 0;
    // The frame copies: `next` is written by the next record; the other holds the last frame viewed.
    ComPtr<ID3D12Resource> pictures[2];
    uint32_t width = 0, height = 0;
    DXGI_FORMAT pictureFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t next = 0;
    bool viewed = false;
    uint64_t viewedFrame = 0;
    uint64_t records = 0;
    bool failed = false;
    const char* failedWhy = "";
    std::vector<Retired> retired;
};
View gView;

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[700]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE layer_view ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

// The typed format a view of the back buffer reads and writes it with; UNKNOWN: a format the view does not draw into
// (swap chains have these four).
DXGI_FORMAT TypedOf(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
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

// Adds a transition unless the states are the same (a transition to the state it is in is an error).
void Add(D3D12_RESOURCE_BARRIER* barriers, UINT& count, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    if (resource && before != after) barriers[count++] = Transition(resource, before, after);
}

template <typename T>
void Retire(View& view, ComPtr<T>& object)
{
    if (!object) return;
    Retired entry;
    entry.object = object;
    entry.until = view.records + kRetireRecords;
    view.retired.push_back(std::move(entry));
    object.Reset();
}

void Prune(View& view)
{
    view.retired.erase(std::remove_if(view.retired.begin(), view.retired.end(),
        [&](const Retired& entry) { return entry.until <= view.records; }), view.retired.end());
}

bool Fail(View& view, const char* why, HRESULT hr) noexcept
{
    view.failed = true;
    view.failedWhy = why;
    Log(L"off for this chain: %hs 0x%08X", why, unsigned(hr));
    return false;
}

// Root signature and descriptor heaps, once per device.
bool EnsureObjects(View& view) noexcept
{
    if (view.root) return true;
    const HMODULE d3d12 = single_module::LoadSystemModule(L"d3d12.dll");
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    if (!serialize) return Fail(view, "root_serializer_unavailable", E_NOINTERFACE);

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = kTable;
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0, 0, kConstants};
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable = {1, &range};
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 2;
    rootDesc.pParameters = parameters;
    rootDesc.NumStaticSamplers = 1;
    rootDesc.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> blob;
    HRESULT hr = serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
    if (FAILED(hr) || !blob) return Fail(view, "root_signature", hr);
    hr = view.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&view.root));
    if (FAILED(hr) || !view.root) return Fail(view, "root_signature_object", hr);

    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.NumDescriptors = kSlots * kTable;
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = view.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&view.views));
    if (FAILED(hr) || !view.views) return Fail(view, "view_heap", hr);
    heap.NumDescriptors = kSlots;
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    hr = view.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&view.targets));
    if (FAILED(hr) || !view.targets) return Fail(view, "target_heap", hr);
    view.viewSize = view.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    view.targetSize = view.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

// The pipeline for a back buffer of `format` (typed), blending the view over it by its alpha; the back buffer's own
// alpha is kept.
bool EnsurePipeline(View& view, DXGI_FORMAT format) noexcept
{
    if (!EnsureObjects(view)) return false;
    if (view.pipeline && view.pipelineFormat == format) return true;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = view.root.Get();
    desc.VS = dxbc::ViewVS;
    desc.PS = dxbc::ViewPS;
    D3D12_RENDER_TARGET_BLEND_DESC& blend = desc.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
    blend.DestBlendAlpha = D3D12_BLEND_ONE;
    blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    desc.SampleMask = ~0u;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT hr = view.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
    if (FAILED(hr) || !pipeline) return Fail(view, "pipeline", hr);
    Retire(view, view.pipeline);
    view.pipeline = pipeline;
    view.pipelineFormat = format;
    return true;
}

// The two frame copies, at the back buffer's size and in its own format (a copy needs the same one).
bool EnsurePictures(View& view, const D3D12_RESOURCE_DESC& backBuffer) noexcept
{
    const uint32_t width = uint32_t(backBuffer.Width), height = backBuffer.Height;
    if (view.pictures[0] && view.pictures[1] && view.width == width && view.height == height
        && view.pictureFormat == backBuffer.Format)
        return true;
    Retire(view, view.pictures[0]);
    Retire(view, view.pictures[1]);
    view.viewed = false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = backBuffer.Format;
    desc.SampleDesc.Count = 1;
    for (ComPtr<ID3D12Resource>& picture : view.pictures) {
        const HRESULT hr = view.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kRest, nullptr,
            IID_PPV_ARGS(&picture));
        if (FAILED(hr) || !picture) {
            Log(L"frame copy %ux%u format %u was not created: 0x%08X", width, height, unsigned(backBuffer.Format), unsigned(hr));
            view.pictures[0].Reset();
            view.pictures[1].Reset();
            return false;
        }
        picture->SetName(L"RTXMFG SceneFeed layer view frame");
    }
    view.width = width;
    view.height = height;
    view.pictureFormat = backBuffer.Format;
    view.next = 0;
    return true;
}

bool Refuse(Outcome& out, const char* why) noexcept
{
    out.drawn = false;
    out.before = nullptr;
    out.why = why;
    return false;
}
}

bool Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Inputs& in, Outcome& out) noexcept
{
    out = Outcome{};
    try {
        View& view = gView;
        ++view.records;
        Prune(view);
        if (in.view == live_policy::LayerView::eOff) return Refuse(out, "off");
        if (!device || !list || !in.backBuffer || in.slot >= kSlots) return Refuse(out, "inputs");
        if (view.device && view.device.Get() != device) return Refuse(out, "another_device");
        if (view.failed) return Refuse(out, view.failedWhy);
        const D3D12_RESOURCE_DESC desc = in.backBuffer->GetDesc();
        const DXGI_FORMAT typed = TypedOf(desc.Format);
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || typed == DXGI_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1
            || desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || !desc.Width || !desc.Height)
            return Refuse(out, "format");
        if (!view.device) view.device = device;
        if (!EnsurePipeline(view, typed)) return Refuse(out, view.failedWhy);
        if (!EnsurePictures(view, desc)) return Refuse(out, "frame_copy");

        const uint32_t now = view.next, before = now ^ 1u;
        ID3D12Resource* const picture = view.pictures[now].Get();
        ID3D12Resource* const previous = view.pictures[before].Get();
        const bool history = view.viewed && in.frame == view.viewedFrame + 1;
        const bool feedSized = in.feedWidth && in.feedHeight;
        ID3D12Resource* const depth = feedSized ? in.depth : nullptr;
        ID3D12Resource* const motion = feedSized ? in.motion : nullptr;

        // This slot's descriptors: its last list has finished (the caller reuses a slot only then).
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = view.views->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = view.views->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(in.slot) * kTable * view.viewSize;
        gpu.ptr += UINT64(in.slot) * kTable * view.viewSize;
        D3D12_SHADER_RESOURCE_VIEW_DESC read{};
        read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        read.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        read.Texture2D.MipLevels = 1;
        const auto at = [&](uint32_t index) {
            D3D12_CPU_DESCRIPTOR_HANDLE handle = cpu;
            handle.ptr += SIZE_T(index) * view.viewSize;
            return handle;
        };
        read.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateShaderResourceView(depth, &read, at(0));
        read.Format = DXGI_FORMAT_R16G16_FLOAT;
        device->CreateShaderResourceView(motion, &read, at(1));
        read.Format = typed;
        device->CreateShaderResourceView(picture, &read, at(2));
        device->CreateShaderResourceView(previous, &read, at(3));
        D3D12_CPU_DESCRIPTOR_HANDLE target = view.targets->GetCPUDescriptorHandleForHeapStart();
        target.ptr += SIZE_T(in.slot) * view.targetSize;
        D3D12_RENDER_TARGET_VIEW_DESC write{};
        write.Format = typed;
        write.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(in.backBuffer, &write, target);

        // The frame as it is, then the view over it.
        D3D12_RESOURCE_BARRIER barriers[5];
        UINT count = 0;
        Add(barriers, count, in.backBuffer, in.backBufferState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Add(barriers, count, picture, kRest, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(count, barriers);
        list->CopyResource(picture, in.backBuffer);
        count = 0;
        Add(barriers, count, in.backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Add(barriers, count, picture, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
        Add(barriers, count, previous, kRest, kRead);
        Add(barriers, count, depth, kRest, kRead);
        Add(barriers, count, motion, kRest, kRead);
        list->ResourceBarrier(count, barriers);

        ViewConstants constants{};
        constants.outWidth = float(desc.Width);
        constants.outHeight = float(desc.Height);
        constants.feedWidth = feedSized ? float(in.feedWidth) : 1.0f;
        constants.feedHeight = feedSized ? float(in.feedHeight) : 1.0f;
        constants.mode = uint32_t(in.view);
        constants.flags = (depth ? kHasDepth : 0u) | (in.sceneDepth ? kSceneDepth : 0u) | (in.reversedKnown ? kReversedKnown : 0u)
            | (in.reversed ? kReversed : 0u) | (motion ? kHasMotion : 0u) | (history ? kHistory : 0u);
        constants.encoding = uint32_t(in.encoding);
        constants.opacity = float(live_policy::LayerViewOpacity(int(in.opacityPercent))) / 100.0f;
        ID3D12DescriptorHeap* const heaps[] = {view.views.Get()};
        const D3D12_VIEWPORT viewport = {0.0f, 0.0f, float(desc.Width), float(desc.Height), 0.0f, 1.0f};
        const D3D12_RECT scissor = {0, 0, LONG(desc.Width), LONG(desc.Height)};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(view.root.Get());
        list->SetPipelineState(view.pipeline.Get());
        list->SetGraphicsRoot32BitConstants(0, kConstants, &constants, 0);
        list->SetGraphicsRootDescriptorTable(1, gpu);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(1, &target, FALSE, nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);

        count = 0;
        Add(barriers, count, in.backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, in.backBufferState);
        Add(barriers, count, picture, kRead, kRest);
        Add(barriers, count, previous, kRead, kRest);
        Add(barriers, count, depth, kRead, kRest);
        Add(barriers, count, motion, kRead, kRest);
        list->ResourceBarrier(count, barriers);

        view.next = before;
        view.viewed = true;
        view.viewedFrame = in.frame;
        out.drawn = true;
        out.before = picture;
        out.why = "";
        return true;
    } catch (...) {
        return Refuse(out, "exception");
    }
}

bool Holding() noexcept
{
    const View& view = gView;
    return view.device || view.root || view.pipeline || view.pictures[0] || view.pictures[1] || !view.retired.empty();
}

void Release() noexcept
{
    try {
        gView = View{};
    } catch (...) {}
}
}
