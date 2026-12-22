// xemfglive.3: the menu proxy's own back buffers (overlay_back_buffers.h).
#include "overlay_back_buffers.h"
#include "overlay_native.h"
#include "overlay_device_identity.h"
#include "scene_feed/live_policy.h"
#include "d3d12_fence.h"
#include "overlay_platform.h"
#include "single_module.h"
#include "ui_host.h"
#include <d3dcompiler.h>
#include <cstdio>

namespace single_overlay::proxy
{
using Microsoft::WRL::ComPtr;
namespace
{
// d3d12dlss.1: the stretch of a scaled chain (BackBuffers::CreateScaled), compiled at run time by the system compiler
// (no link dependency), as the DirectX 11 bridge's (scene_feed/live_bridge.cpp). One triangle covers the target,
// (-1, 1), (3, 1), (-1, -3), with the image's (0, 0) at the top left; the image is read through a clamped linear
// sampler. The view has the buffers' format, so values go through as they are (an HDR10 image stays encoded).
constexpr char kStretchShaders[] = R"(
Texture2D<float4> image : register(t0);
SamplerState linearClamp : register(s0);

struct Corner
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

Corner StretchVS(uint index : SV_VertexID)
{
    Corner corner;
    corner.uv = float2(float((index << 1) & 2u), float(index & 2u));
    corner.position = float4(corner.uv.x * 2.0 - 1.0, 1.0 - corner.uv.y * 2.0, 0.0, 1.0);
    return corner;
}

float4 StretchPS(Corner corner) : SV_Target
{
    return image.SampleLevel(linearClamp, corner.uv, 0.0);
}

// optigaps.1: an FP16 game's scRGB (linear, BT.709 primaries, 1.0 = 80 nits) as HDR10 (BT.2020 primaries, ST.2084 over
// 0 to 10000 nits) for an R10G10B10A2 chain in DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, as the bridge converts.
float4 StretchHdr10PS(Corner corner) : SV_Target
{
    const float3 bt709 = image.SampleLevel(linearClamp, corner.uv, 0.0).rgb;
    const float3x3 toBt2020 = { 0.6274040, 0.3292820, 0.0433136,
                                0.0690970, 0.9195400, 0.0113612,
                                0.0163916, 0.0880132, 0.8955950 };
    const float3 nits = max(mul(toBt2020, bt709) * 80.0, 0.0);
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    const float3 y = pow(saturate(nits / 10000.0), m1);
    return float4(pow((c1 + c2 * y) / (1.0 + c3 * y), m2), 1.0);
}
)";

// optigaps.1: the game's FP16 buffers drawn into an HDR10 chain.
bool EncodesHdr10(DXGI_FORMAT game, DXGI_FORMAT chain) noexcept
{
    return game == DXGI_FORMAT_R16G16B16A16_FLOAT && chain == DXGI_FORMAT_R10G10B10A2_UNORM;
}

constexpr const wchar_t* kSection = L"XeMFG";
constexpr const wchar_t* kKey = L"ProxyBackBuffers";
enum class Setting { eOn, eOff, eInvalid, eMissing };

Setting ReadSetting(const std::wstring& path) noexcept
{
    return standalone_ui::ReadOnOff(kSection, kKey, path.c_str(), Setting::eMissing);
}

// Games whose renderer ignores window size changes. Cyberpunk 2077 in Borderless Windowed gives its renderer the
// configured resolution on WM_SIZE, so the nudge never reaches ResizeBuffers.
bool KnownGame() noexcept
{
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* leaf = length && length < MAX_PATH ? wcsrchr(path, L'\\') : nullptr;
    if (!leaf) return false;
    for (const wchar_t* game : {L"Cyberpunk2077.exe"})
        if (!_wcsicmp(leaf + 1, game)) return true;
    return false;
}
}

BackBufferChoice ChooseBackBuffers() noexcept
{
    static const BackBufferChoice choice = [] {
        try {
            switch (ReadSetting(standalone_ui::SettingsPath("RTX40MFG-UI.ini"))) {
            case Setting::eOn: return BackBufferChoice::eSettingOn;
            case Setting::eOff: return BackBufferChoice::eSettingOff;
            case Setting::eInvalid:
                single_module::Log(L"MFG_PROXY_UI XeMFG live switching: [XeMFG] ProxyBackBuffers is not 1 or 0; it is ignored");
                break;
            case Setting::eMissing: break;
            }
        } catch (...) {}
        return KnownGame() ? BackBufferChoice::eKnownGame : BackBufferChoice::eNotNeeded;
    }();
    return choice;
}

bool BackBuffersChosen(BackBufferChoice choice) noexcept
{
    return choice == BackBufferChoice::eSettingOn || choice == BackBufferChoice::eKnownGame;
}

const wchar_t* ChoiceText(BackBufferChoice choice) noexcept
{
    switch (choice) {
    case BackBufferChoice::eSettingOff: return L"[XeMFG] ProxyBackBuffers=0";
    case BackBufferChoice::eSettingOn: return L"[XeMFG] ProxyBackBuffers=1";
    case BackBufferChoice::eKnownGame: return L"a game known to ignore window size changes";
    case BackBufferChoice::eNotNeeded: break;
    }
    return L"the game resizes with its window";
}

bool RememberIgnoredResize() noexcept
{
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return false;
    try {
        const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
        if (path.empty() || ReadSetting(path) != Setting::eMissing) return false;   // the player's choice stands
        const bool written = WritePrivateProfileStringW(kSection, kKey, L"1", path.c_str()) && ReadSetting(path) == Setting::eOn;
        single_module::Log(written
            ? L"MFG_PROXY_UI XeMFG live switching: the game ignored the window nudge; [XeMFG] ProxyBackBuffers=1 written, so from its next launch a switch needs no resize"
            : L"MFG_PROXY_UI XeMFG live switching: the game ignored the window nudge; [XeMFG] ProxyBackBuffers=1 could not be written");
        return written;
    } catch (...) {
        return false;
    }
}

namespace
{
// A copy waits this long for its slot's previous copy, a drain for the queue (a GPU that stalls this long has hung).
constexpr DWORD kSlotWaitMs = 1000;
constexpr DWORD kDrainWaitMs = 2000;

// The 8-bit formats a game may view as sRGB: DXGI allows that on a chain's own buffers, D3D12 on a resource of the
// typed format only with fully typed format casting.
bool HasSrgbView(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM;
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
}

void BackBuffers::Once(uint32_t bit, const wchar_t* text) noexcept
{
    if (logged_ & bit) return;
    logged_ |= bit;
    single_module::Log(text);
}

bool BackBuffers::Create(IDXGISwapChain1* chain, IUnknown* queue, std::string& reason) noexcept
{
    std::lock_guard lock(mutex_);
    if (active_.load()) return true;
    try {
        if (CreateLocked(chain, queue, reason)) {
            active_ = true;
            return true;
        }
    } catch (...) {
        reason = "exception";
    }
    ResetLocked();   // nothing is kept from a refused start (no copy was ever submitted)
    return false;
}

bool BackBuffers::CreateScaled(IDXGISwapChain1* chain, IUnknown* queue, const DXGI_SWAP_CHAIN_DESC1& game,
    std::string& reason) noexcept
{
    std::lock_guard lock(mutex_);
    if (active_.load()) { reason = "active"; return false; }
    try {
        if (CreateLocked(chain, queue, reason, &game)) {
            active_ = true;
            return true;
        }
    } catch (...) {
        reason = "exception";
    }
    ResetLocked();
    return false;
}

bool BackBuffers::CreateLocked(IDXGISwapChain1* chain, IUnknown* queue, std::string& reason, const DXGI_SWAP_CHAIN_DESC1* game)
{
    if (!chain || !queue) { reason = "no_chain"; return false; }
    InternalScope internal;
    if (!native::Unwrap(queue, queue_) || !queue_) { reason = "queue"; return false; }
    if (queue_->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) { reason = "queue_type"; return false; }
    if (FAILED(queue_->GetDevice(IID_PPV_ARGS(&device_))) || !device_) { reason = "device"; return false; }
    if (device_->GetNodeCount() != 1) { reason = "multi_node"; return false; }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (FAILED(chain->GetDesc1(&desc))) { reason = "chain_desc"; return false; }
    for (auto& slot : slots_)
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)))) {
            reason = "allocator";
            return false;
        }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots_[0].allocator.Get(), nullptr,
            IID_PPV_ARGS(&list_))) || FAILED(list_->Close())) { reason = "command_list"; return false; }
    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) { reason = "fence"; return false; }
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event_) { reason = "event"; return false; }
    if (!game) return CreateBuffers(desc, reason);
    // d3d12dlss.1: the game's own size, the chain's format; the stretch is made now (not at a Present). optigaps.1: or FP16
    // game buffers on an HDR10 chain, the stretch encoding.
    const bool encode = EncodesHdr10(game->Format, desc.Format);
    if (game->Format != desc.Format && !encode) { reason = "scaled_format"; return false; }
    encode_ = encode;
    if (!EnsureStretch(desc.Format, reason) || !CreateBuffers(*game, reason)) return false;
    chainWidth_ = desc.Width;
    chainHeight_ = desc.Height;
    scaled_ = true;
    return true;
}

bool BackBuffers::EnsureStretch(DXGI_FORMAT target, std::string& reason) noexcept
{
    if (stretchPipeline_ && stretchFormat_ == target && stretchEncode_ == encode_.load()) return true;
    if (!device_) { reason = "stretch_device"; return false; }
    if (!stretchRoot_) {
        // System32's compiler and serialiser, resolved at run time (no d3dcompiler or d3d12 import).
        const HMODULE compiler = single_module::LoadSystemModule(L"d3dcompiler_47.dll");
        const auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
        const HMODULE d3d12 = single_module::LoadSystemModule(L"d3d12.dll");
        using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        if (!compile || !serialize) { reason = "stretch_compiler"; return false; }
        ComPtr<ID3DBlob> vertex, pixel, errors;
        if (FAILED(compile(kStretchShaders, sizeof(kStretchShaders) - 1, "rtxmfg_scaled_chain", nullptr, nullptr, "StretchVS",
                "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vertex, &errors)) || !vertex) {
            reason = "stretch_vertex";
            return false;
        }
        errors.Reset();
        if (FAILED(compile(kStretchShaders, sizeof(kStretchShaders) - 1, "rtxmfg_scaled_chain", nullptr, nullptr, "StretchPS",
                "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &pixel, &errors)) || !pixel) {
            reason = "stretch_pixel";
            return false;
        }
        errors.Reset();
        ComPtr<ID3DBlob> hdr10;
        if (FAILED(compile(kStretchShaders, sizeof(kStretchShaders) - 1, "rtxmfg_scaled_chain", nullptr, nullptr,
                "StretchHdr10PS", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &hdr10, &errors)) || !hdr10) {
            reason = "stretch_hdr10_pixel";
            return false;
        }
        // A table with the image for the pixel shader, and its sampler. No input layout: the triangle comes from the
        // vertex index.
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
        ComPtr<ID3DBlob> blob, messages;
        ComPtr<ID3D12RootSignature> root;
        if (FAILED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages)) || !blob
            || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))
            || !root) {
            reason = "stretch_root_signature";
            return false;
        }
        // One view of each kind per copy slot (a slot is reused only once its copy finished on the GPU).
        ComPtr<ID3D12DescriptorHeap> views, targets;
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = UINT(slots_.size());
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&views))) || !views) { reason = "stretch_views"; return false; }
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&targets))) || !targets) { reason = "stretch_targets"; return false; }
        const auto* vertexBytes = static_cast<const unsigned char*>(vertex->GetBufferPointer());
        const auto* pixelBytes = static_cast<const unsigned char*>(pixel->GetBufferPointer());
        stretchVertex_.assign(vertexBytes, vertexBytes + vertex->GetBufferSize());
        stretchPixel_.assign(pixelBytes, pixelBytes + pixel->GetBufferSize());
        const auto* hdr10Bytes = static_cast<const unsigned char*>(hdr10->GetBufferPointer());
        stretchHdr10Pixel_.assign(hdr10Bytes, hdr10Bytes + hdr10->GetBufferSize());
        stretchRoot_ = root;
        stretchViews_ = views;
        stretchTargets_ = targets;
        viewStep_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        targetStep_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    // Nothing is blended, culled or tested: every pixel of the chain's buffer takes the value sampled for it.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = stretchRoot_.Get();
    desc.VS = {stretchVertex_.data(), stretchVertex_.size()};
    const bool encode = encode_.load();
    const auto& pixelCode = encode ? stretchHdr10Pixel_ : stretchPixel_;
    desc.PS = {pixelCode.data(), pixelCode.size()};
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
    desc.RTVFormats[0] = target;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    if (FAILED(device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))) || !pipeline) {
        reason = "stretch_pipeline";
        return false;
    }
    stretchPipeline_ = pipeline;
    stretchFormat_ = target;
    stretchEncode_ = encode;
    return true;
}

// The game's frame over the whole of the chain's buffer, on the open list, both back in the present state after it.
void BackBuffers::Stretch(ID3D12Resource* from, ID3D12Resource* to, uint32_t slot,
                          const DXGI_PRESENT_PARAMETERS* update) noexcept
{
    const D3D12_RESOURCE_BARRIER before[2] = {
        Transition(from, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(to, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    const D3D12_RESOURCE_BARRIER after[2] = {
        Transition(to, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT),
        Transition(from, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PRESENT)};
    list_->ResourceBarrier(2, before);
    D3D12_CPU_DESCRIPTOR_HANDLE view = stretchViews_->GetCPUDescriptorHandleForHeapStart();
    view.ptr += SIZE_T(slot) * viewStep_;
    D3D12_GPU_DESCRIPTOR_HANDLE shaderView = stretchViews_->GetGPUDescriptorHandleForHeapStart();
    shaderView.ptr += UINT64(slot) * viewStep_;
    D3D12_CPU_DESCRIPTOR_HANDLE target = stretchTargets_->GetCPUDescriptorHandleForHeapStart();
    target.ptr += SIZE_T(slot) * targetStep_;
    D3D12_SHADER_RESOURCE_VIEW_DESC image{};
    image.Format = desc_.Format;
    image.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    image.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    image.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(from, &image, view);
    D3D12_RENDER_TARGET_VIEW_DESC output{};
    output.Format = stretchFormat_;
    output.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(to, &output, target);
    list_->SetGraphicsRootSignature(stretchRoot_.Get());
    ID3D12DescriptorHeap* const heaps[] = {stretchViews_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    list_->SetGraphicsRootDescriptorTable(0, shaderView);
    list_->SetPipelineState(stretchPipeline_.Get());
    list_->OMSetRenderTargets(1, &target, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, float(chainWidth_), float(chainHeight_), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(chainWidth_), LONG(chainHeight_)};
    list_->RSSetViewports(1, &viewport);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (update && update->DirtyRectsCount) {
        for (UINT i = 0; i < update->DirtyRectsCount; ++i) {
            list_->RSSetScissorRects(1, &update->pDirtyRects[i]);
            list_->DrawInstanced(3, 1, 0, 0);
        }
    } else {
        list_->RSSetScissorRects(1, &scissor);
        list_->DrawInstanced(3, 1, 0, 0);
    }
    list_->ResourceBarrier(2, after);
}

bool BackBuffers::RecreateScaled(IDXGISwapChain1* chain, const DXGI_SWAP_CHAIN_DESC1& game, std::string& reason) noexcept
{
    std::lock_guard lock(mutex_);
    chainBuffers_.clear();
    buffers_.clear();
    try {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        InternalScope internal;
        if (!device_ || !chain || FAILED(chain->GetDesc1(&desc))) reason = "chain_desc";
        else if (game.Format != desc.Format && !EncodesHdr10(game.Format, desc.Format)) reason = "scaled_format";
        else if (encode_ = EncodesHdr10(game.Format, desc.Format); EnsureStretch(desc.Format, reason) && CreateBuffers(game, reason)) {
            chainWidth_ = desc.Width;
            chainHeight_ = desc.Height;
            scaled_ = true;
            return true;
        }
    } catch (...) {
        reason = "exception";
    }
    active_ = false;
    scaled_ = false;
    return false;
}

bool BackBuffers::Current(ID3D12Resource*& texture, DXGI_SWAP_CHAIN_DESC1& desc, ID3D12Fence*& ready, uint64_t& value) noexcept
{
    texture = nullptr;
    ready = nullptr;
    value = 0;
    std::lock_guard lock(mutex_);
    const UINT index = index_.load();
    if (!active_.load() || index >= buffers_.size() || !lastCopy_ || !fence_) return false;
    ready = fence_.Get();
    value = lastCopy_;
    texture = buffers_[index].Get();
    desc = desc_;
    return texture != nullptr;
}

void BackBuffers::ResetLocked() noexcept
{
    active_ = false;
    chainBuffers_.clear();
    buffers_.clear();
    list_.Reset();
    for (auto& slot : slots_) slot = Slot{};
    fence_.Reset();
    if (event_) CloseHandle(event_);
    event_ = nullptr;
    fenceValue_ = 0;
    lastCopy_ = 0;
    signalPending_ = false;
    scaled_ = false;
    encode_ = false;
    stretchEncode_ = false;
    chainWidth_ = chainHeight_ = 0;
    stretchPipeline_.Reset();
    stretchRoot_.Reset();
    stretchViews_.Reset();
    stretchTargets_.Reset();
    stretchFormat_ = DXGI_FORMAT_UNKNOWN;
    device_.Reset();
    queue_.Reset();
}

// Committed resources as the chain's buffers are: its size, format and count, render-target (and unordered-access
// when the chain allows it) in the present state.
bool BackBuffers::CreateBuffers(const DXGI_SWAP_CHAIN_DESC1& desc, std::string& reason) noexcept
{
    if (desc.SampleDesc.Count != 1 || desc.Stereo) { reason = "chain_samples"; return false; }
    if (desc.BufferCount < 2 || desc.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS) { reason = "buffer_count"; return false; }
    if (!desc.Width || !desc.Height || desc.Format == DXGI_FORMAT_UNKNOWN) { reason = "chain_size"; return false; }
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    if (HasSrgbView(desc.Format) && (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof options))
            || !options.CastingFullyTypedFormatSupported)) {
        reason = "format_casting";
        return false;
    }
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC resource{};
    resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource.Width = desc.Width;
    resource.Height = desc.Height;
    resource.DepthOrArraySize = 1;
    resource.MipLevels = 1;
    resource.Format = desc.Format;
    resource.SampleDesc.Count = 1;
    resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) resource.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    std::vector<ComPtr<ID3D12Resource>> buffers(desc.BufferCount);
    for (UINT i = 0; i < desc.BufferCount; ++i) {
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resource, D3D12_RESOURCE_STATE_PRESENT,
                nullptr, IID_PPV_ARGS(&buffers[i]))) || !buffers[i]) {
            reason = "buffer_memory";
            return false;
        }
        wchar_t name[48]{};
        swprintf_s(name, L"MFG Unlocker back buffer %u", i);
        buffers[i]->SetName(name);
    }
    buffers_ = std::move(buffers);
    lastCopy_ = 0;
    desc_ = desc;
    index_ = 0;
    return true;
}

HRESULT BackBuffers::Get(UINT index, REFIID riid, void** output) noexcept
{
    if (!output) return E_POINTER;
    *output = nullptr;
    std::lock_guard lock(mutex_);
    if (index >= buffers_.size()) return DXGI_ERROR_INVALID_CALL;
    return buffers_[index]->QueryInterface(riid, output);
}

bool BackBuffers::WaitFence(uint64_t value, DWORD milliseconds) noexcept
{
    return d3d12_fence::Wait(fence_.Get(), value, event_, milliseconds);
}

// The current chain's buffers, as native resources on our device at our size and format.
bool BackBuffers::ChainBuffers(IDXGISwapChain3* chain) noexcept
{
    if (!chainBuffers_.empty()) return true;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (FAILED(chain->GetDesc1(&desc)) || !desc.BufferCount || desc.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS) return false;
    ComPtr<IUnknown> expectedDevice;
    if (!dx12::DeviceIdentity(device_.Get(), expectedDevice)) return false;
    std::vector<ComPtr<ID3D12Resource>> buffers(desc.BufferCount);
    for (UINT i = 0; i < desc.BufferCount; ++i) {
        ComPtr<ID3D12Resource> exposed;
        ComPtr<ID3D12Device> owner;
        ComPtr<IUnknown> identity;
        if (FAILED(chain->GetBuffer(i, IID_PPV_ARGS(&exposed))) || !native::Unwrap(exposed.Get(), buffers[i]) || !buffers[i]
            || FAILED(buffers[i]->GetDevice(IID_PPV_ARGS(&owner))) || !dx12::DeviceIdentity(owner.Get(), identity)
            || identity.Get() != expectedDevice.Get())
            return false;
        const auto resource = buffers[i]->GetDesc();
        // d3d12dlss.1: a scaled chain's buffers have the chain's own (larger) size.
        const bool sized = scaled_.load() ? resource.Width == desc.Width && resource.Height == desc.Height
            : resource.Width == desc_.Width && resource.Height == desc_.Height;
        // optigaps.1: an encoding chain's buffers have its own (HDR10) format.
        const DXGI_FORMAT format = scaled_.load() ? desc.Format : desc_.Format;
        if (resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !sized || resource.Format != format
            || resource.SampleDesc.Count != 1 || resource.MipLevels != 1 || resource.DepthOrArraySize != 1) {
            Once(1u << 4, L"MFG_PROXY_UI XeMFG back buffers: the swap chain's buffers differ from the game's (size or format); frames are not copied");
            return false;
        }
    }
    chainBuffers_ = std::move(buffers);
    if (scaled_.load()) {
        chainWidth_ = desc.Width;
        chainHeight_ = desc.Height;
    }
    return true;
}

HRESULT BackBuffers::MapUpdate(IDXGISwapChain3* chain, const DXGI_PRESENT_PARAMETERS& input, Update& output) noexcept
{
    try {
        std::lock_guard lock(mutex_);
        lastCopy_ = 0;
        if (!chain || !active_.load() || (input.DirtyRectsCount && !input.pDirtyRects) ||
            (input.pScrollOffset && !input.pScrollRect)) return DXGI_ERROR_INVALID_CALL;
        InternalScope internal;
        if (!ChainBuffers(chain)) return DXGI_ERROR_WAS_STILL_DRAWING;
        const scene_feed::live_policy::PresentGeometry geometry{desc_.Width, desc_.Height,
            scaled_.load() ? chainWidth_ : desc_.Width, scaled_.load() ? chainHeight_ : desc_.Height};
        output.params = input;
        output.dirty.resize(input.DirtyRectsCount);
        for (UINT i = 0; i < input.DirtyRectsCount; ++i)
            if (!geometry.Map(input.pDirtyRects[i], output.dirty[i])) return DXGI_ERROR_INVALID_CALL;
        output.params.pDirtyRects = output.dirty.empty() ? nullptr : output.dirty.data();
        if (input.pScrollRect) {
            const POINT delta = input.pScrollOffset ? *input.pScrollOffset : POINT{};
            if (!geometry.Scroll(*input.pScrollRect, delta, output.scroll, output.offset)) return DXGI_ERROR_INVALID_CALL;
            output.params.pScrollRect = &output.scroll;
            if (input.pScrollOffset) output.params.pScrollOffset = &output.offset;
        }
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

bool BackBuffers::Copy(IDXGISwapChain3* chain, const DXGI_PRESENT_PARAMETERS* update) noexcept
{
    try {
        std::lock_guard lock(mutex_);
        lastCopy_ = 0;
        if (!active_.load() || !chain) return false;
        InternalScope internal;
        if (signalPending_) {
            // The previous list was executed. Fence it before the same allocator is considered again.
            if (FAILED(queue_->Signal(fence_.Get(), fenceValue_))) return false;
            signalPending_ = false;
        }
        if (!ChainBuffers(chain)) {
            Once(1u << 0, L"MFG_PROXY_UI XeMFG back buffers: the swap chain's buffers could not be taken; frames are not copied");
            return false;
        }
        const UINT target = chain->GetCurrentBackBufferIndex();
        const UINT source = index_.load();
        if (target >= chainBuffers_.size() || source >= buffers_.size()) return false;
        Slot& slot = slots_[copies_ % slots_.size()];
        if (!WaitFence(slot.fence, kSlotWaitMs)) {
            Once(1u << 1, L"MFG_PROXY_UI XeMFG back buffers: an earlier copy did not finish within a second; this frame is not copied");
            return false;
        }
        if (FAILED(slot.allocator->Reset()) || FAILED(list_->Reset(slot.allocator.Get(), nullptr))) {
            Once(1u << 2, L"MFG_PROXY_UI XeMFG back buffers: the copy's command list could not be reset; frames are not copied");
            return false;
        }
        ID3D12Resource* const from = buffers_[source].Get();
        ID3D12Resource* const to = chainBuffers_[target].Get();
        if (scaled_.load()) {
            Stretch(from, to, uint32_t(copies_ % slots_.size()), update);   // d3d12dlss.1
        } else {
            const D3D12_RESOURCE_BARRIER before[2] = {
                Transition(from, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
                Transition(to, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
            const D3D12_RESOURCE_BARRIER after[2] = {
                Transition(to, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
                Transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT)};
            list_->ResourceBarrier(2, before);
            if (update && update->DirtyRectsCount) {
                D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
                src.pResource = from;
                dst.pResource = to;
                src.Type = dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                for (UINT i = 0; i < update->DirtyRectsCount; ++i) {
                    const RECT& rect = update->pDirtyRects[i];
                    const D3D12_BOX box{UINT(rect.left), UINT(rect.top), 0, UINT(rect.right), UINT(rect.bottom), 1};
                    list_->CopyTextureRegion(&dst, box.left, box.top, 0, &src, &box);
                }
            } else {
                list_->CopyResource(to, from);
            }
            list_->ResourceBarrier(2, after);
        }
        if (FAILED(list_->Close())) {
            Once(1u << 3, L"MFG_PROXY_UI XeMFG back buffers: the copy's command list did not close; frames are not copied");
            return false;
        }
        ID3D12CommandList* lists[] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        slot.fence = ++fenceValue_;
        if (FAILED(queue_->Signal(fence_.Get(), slot.fence))) {
            signalPending_ = true;
            Once(1u << 5, L"MFG_PROXY_UI copy fence signal failed, withholding the frame from other queues");
            return false;
        }
        if (!update) lastCopy_ = slot.fence;  // a partial image cannot feed the full-frame upscaler
        ++copies_;
        return true;
    } catch (...) {
        return false;
    }
}

void BackBuffers::Presented(UINT chainBefore, UINT chainAfter) noexcept
{
    std::lock_guard lock(mutex_);
    if (chainBefore != chainAfter && !buffers_.empty()) index_ = (index_.load() + 1) % UINT(buffers_.size());
}

bool BackBuffers::Released() const noexcept
{
    std::lock_guard lock(mutex_);
    for (const auto& buffer : buffers_) {
        ID3D12Resource* const resource = buffer.Get();
        resource->AddRef();
        if (resource->Release() != 1) return false;
    }
    return true;
}

bool BackBuffers::Drain() noexcept
{
    std::lock_guard lock(mutex_);
    if (!queue_ || !fence_) return true;
    const uint64_t value = ++fenceValue_;
    if (FAILED(queue_->Signal(fence_.Get(), value))) return false;
    signalPending_ = false;   // this later point on the same queue covers the copy too
    return WaitFence(value, kDrainWaitMs);
}

void BackBuffers::ForgetChain() noexcept
{
    std::lock_guard lock(mutex_);
    chainBuffers_.clear();
}

bool BackBuffers::Recreate(IDXGISwapChain1* chain, std::string& reason) noexcept
{
    std::lock_guard lock(mutex_);
    chainBuffers_.clear();
    buffers_.clear();
    DXGI_SWAP_CHAIN_DESC1 desc{};
    InternalScope internal;
    scaled_ = false;
    if (!chain || FAILED(chain->GetDesc1(&desc))) reason = "chain_desc";
    else if (CreateBuffers(desc, reason)) return true;
    active_ = false;
    return false;
}

void BackBuffers::Destroy() noexcept
{
    // Stop new copies before marking the queue. On a live-device timeout the queue can still
    // reference the virtual buffers, the chain and our command objects. Keep them for the process.
    active_ = false;
    const bool idle = Drain();
    std::lock_guard lock(mutex_);
    if (!idle && device_ && SUCCEEDED(device_->GetDeviceRemovedReason())) {
        single_module::Log(L"MFG_PROXY_UI back buffers still in flight during release, retaining GPU resources");
        for (auto& buffer : buffers_) (void)buffer.Detach();
        for (auto& buffer : chainBuffers_) (void)buffer.Detach();
        for (auto& slot : slots_) (void)slot.allocator.Detach();
        (void)list_.Detach();
        (void)stretchPipeline_.Detach();
        (void)stretchRoot_.Detach();
        (void)stretchViews_.Detach();
        (void)stretchTargets_.Detach();
        (void)fence_.Detach();
        event_ = nullptr;
        (void)queue_.Detach();
    }
    ResetLocked();
}
}
