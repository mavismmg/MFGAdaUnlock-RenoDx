// SPDX-License-Identifier: MIT
// 1.13.1: a game without any upscaler or frame generation, for scene_feed/: a field of cubes seen by a moving camera,
// drawn into a float target with its depth (and motion vectors, with --velocity), tone mapped into the back buffer,
// with a bar of interface over it.
//
//   scene_app.exe <11|12> [seconds=10] [--velocity] [--resize] [--abrupt]
//
// Prints "scene_app: frames N, last present 0x..., device 0x..." and exits 0 when every present worked.
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <DirectXMath.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

#include "assume_focus.hpp"
#include "crash_note.hpp"

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace {
[[noreturn]] void Fail(const char* what, long code = 0, int exit_code = 1) {
  std::printf("scene_app: FAIL %s (0x%08lx)\n", what, static_cast<unsigned long>(code));
  std::fflush(stdout);
  ExitProcess(exit_code);
}
void Check(HRESULT hr, const char* what) {
  if (FAILED(hr)) Fail(what, hr);
}
constexpr char kShader[] = R"(
cbuffer Frame : register(b0) { row_major float4x4 vp; row_major float4x4 prev; float4 size; };
cbuffer PerDraw : register(b1) { uint first; };
struct V { float4 p : SV_Position; float4 now : TEXCOORD0; float4 old : TEXCOORD1; float3 c : COLOR; float3 w : TEXCOORD2; };
V SceneVs(uint v : SV_VertexID, uint instance : SV_InstanceID) {
  uint n = first + instance;
  static const float3 q[8] = { float3(-1,-1,-1), float3(1,-1,-1), float3(1,1,-1), float3(-1,1,-1),
                               float3(-1,-1,1), float3(1,-1,1), float3(1,1,1), float3(-1,1,1) };
  static const uint i[36] = { 0,2,1,0,3,2, 4,5,6,4,6,7, 0,1,5,0,5,4, 3,7,6,3,6,2, 0,4,7,0,7,3, 1,2,6,1,6,5 };
  float3 at = float3((float(n % 24) - 12) * 4, -2 + 1.5 * sin(n * 1.7), (n / 24) * 4 + 3);
  float3 w = n == 0 ? q[i[v]] * float3(400, 0.1, 400) + float3(0, -5, 0) : q[i[v]] * (0.6 + 0.4 * sin(n)) + at;
  V o; o.p = mul(float4(w, 1), vp); o.now = o.p; o.old = mul(float4(w, 1), prev);
  o.w = w;
  o.c = (0.35 + 0.1 * (v / 6)) * (0.6 + 0.4 * sin(float3(1.3, 2.1, 3.7) * n));
  if (n == 0) o.c = float3(0.2, 0.25, 0.2);
  return o;
}
struct O { float4 c : SV_Target0; float2 m : SV_Target1; };
O ScenePs(V i) {
  O o; float2 a = i.now.xy / i.now.w, b = i.old.xy / i.old.w;
  int3 cell = int3(floor(i.w * 1.5 + 0.01));
  float grid = 0.55 + 0.45 * frac(sin(dot(cell, int3(12, 78, 37)) * 0.71) * 43.5);  // fixed to the surfaces
  o.c = float4(i.c * grid, 1); o.m = (a - b) * float2(0.5, -0.5); return o;
}
float4 FullVs(uint v : SV_VertexID) : SV_Position { return float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1); }
Texture2D<float4> scene : register(t0);
float4 PostPs(float4 p : SV_Position) : SV_Target {
  float3 c = scene.Load(int3(p.xy, 0)).rgb; c = c / (c + 0.6);
  if (p.y > size.y - 40 && p.x < 300) c = frac(p.x / 20) < 0.5 ? 0.9 : 0.1;
  return float4(c, 1);
}
)";
ComPtr<ID3DBlob> Compile(const char* entry, const char* target) {
  ComPtr<ID3DBlob> code, errors;
  const HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors);
  if (FAILED(hr)) {
    if (errors) std::fputs(static_cast<const char*>(errors->GetBufferPointer()), stdout);
    Fail(entry, hr);
  }
  return code;
}
struct Frame {
  XMFLOAT4X4 vp, prev;
  float size[4];
};
constexpr UINT kDraws = 320, kPerDraw = 3;  // a game draws its scene in many calls
XMMATRIX View(double t, UINT w, UINT h) {
  const float x = float(std::sin(t * 1.5) * 6), yaw = float(std::sin(t * 1.3) * 0.8);
  const XMVECTOR eye = XMVectorSet(x, 1.5f, -6, 1), dir = XMVectorSet(std::sin(yaw), -0.08f, std::cos(yaw), 0);
  return XMMatrixLookToLH(eye, dir, XMVectorSet(0, 1, 0, 0)) * XMMatrixPerspectiveFovLH(1.05f, float(w) / float(h), 0.1f, 500);
}

struct App {
  bool velocity = false;
  HWND window = nullptr;
  UINT width = 1280, height = 720;
  virtual ~App() = default;
  virtual void Start() = 0;
  virtual HRESULT Draw(const Frame& frame) = 0;
  virtual void Resize() = 0;
  virtual HRESULT Removed() = 0;
  virtual void Stop() = 0;  // lets go of the swap chain, with the GPU idle
};
DXGI_SWAP_CHAIN_DESC1 ChainDesc(UINT w, UINT h) {
  DXGI_SWAP_CHAIN_DESC1 d{};
  d.Width = w; d.Height = h; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  return d;
}

std::filesystem::path FindNgxCore() {
  wchar_t path[MAX_PATH]{};
  DWORD size = sizeof(path);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ,
                   nullptr, path, &size) == ERROR_SUCCESS) {
    const auto candidate = std::filesystem::path(path) / L"_nvngx.dll";
    if (std::filesystem::exists(candidate)) return candidate;
  }
  std::filesystem::path newest;
  std::filesystem::file_time_type newest_time{};
  std::error_code ec;
  for (const auto& entry :
       std::filesystem::directory_iterator(L"C:\\Windows\\System32\\DriverStore\\FileRepository", ec)) {
    if (entry.path().filename().wstring().rfind(L"nv_dispi.inf_amd64_", 0) != 0) continue;
    const auto candidate = entry.path() / L"_nvngx.dll";
    if (!std::filesystem::exists(candidate)) continue;
    const auto time = std::filesystem::last_write_time(candidate, ec);
    if (newest.empty() || time > newest_time) newest = candidate, newest_time = time;
  }
  return newest;
}


// A DirectX 11 game's own DLSS (Rise of the Tomb Raider): it starts and ends NGX while Streamline already runs, for the
// options menu, and later starts it again and calls DLSS every frame.
struct Ngx11 {
  HMODULE core = nullptr;
  NVSDK_NGX_Parameter* parameters = nullptr;
  NVSDK_NGX_Handle* handle = nullptr;
  template <class F> F Entry(const char* name) {
    const auto found = reinterpret_cast<F>(GetProcAddress(core, name));
    if (!found) Fail(name, 0, 77);
    return found;
  }
  static void Good(NVSDK_NGX_Result result, const char* what) { if (NVSDK_NGX_FAILED(result)) Fail(what, long(result)); }
  void Start(ID3D11Device* device) {
    if (!core) core = LoadLibraryW(FindNgxCore().c_str());
    if (!core) Fail("_nvngx.dll", GetLastError(), 77);
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::wstring folder = std::filesystem::path(exe).parent_path().wstring();
    const wchar_t* paths[]{folder.c_str()};
    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo = {paths, 1};
    using Init = NVSDK_NGX_Result(NVSDK_CONV*)(const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, ID3D11Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
    Good(Entry<Init>("NVSDK_NGX_D3D11_Init_ProjectID")("6f1b7a3e-1d2c-4e5f-9a8b-0c1d2e3f4a5b", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                                                      folder.c_str(), device, NVSDK_NGX_Version_API, &info), "NGX 11 init");
    Good(Entry<NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**)>("NVSDK_NGX_D3D11_GetCapabilityParameters")(&parameters), "NGX 11 parameters");
    int available = 0;
    parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    if (!available) Fail("DLSS SR not available", 0, 77);
  }
  void End(ID3D11Device* device) {
    (void)device;
    Good(Entry<NVSDK_NGX_Result(NVSDK_CONV*)()>("NVSDK_NGX_D3D11_Shutdown")(), "NGX 11 shutdown");
    parameters = nullptr;
  }
  void Create(ID3D11DeviceContext* context, UINT width, UINT height) {
    parameters->Set(NVSDK_NGX_Parameter_Width, width);
    parameters->Set(NVSDK_NGX_Parameter_Height, height);
    parameters->Set(NVSDK_NGX_Parameter_OutWidth, width);
    parameters->Set(NVSDK_NGX_Parameter_OutHeight, height);
    parameters->Set(NVSDK_NGX_Parameter_PerfQualityValue, int(NVSDK_NGX_PerfQuality_Value_DLAA));
    parameters->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, int(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure));
    using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    Good(Entry<CreateFn>("NVSDK_NGX_D3D11_CreateFeature")(context, NVSDK_NGX_Feature_SuperSampling, parameters, &handle), "NGX 11 create");
  }
  void Evaluate(ID3D11DeviceContext* context, ID3D11Resource* color, ID3D11Resource* depth, ID3D11Resource* motion, ID3D11Resource* output, UINT width, UINT height) {
    parameters->Set(NVSDK_NGX_Parameter_Color, color);
    parameters->Set(NVSDK_NGX_Parameter_Depth, depth);
    parameters->Set(NVSDK_NGX_Parameter_MotionVectors, motion);
    parameters->Set(NVSDK_NGX_Parameter_Output, output);
    parameters->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
    parameters->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
    parameters->Set(NVSDK_NGX_Parameter_MV_Scale_X, float(width));  // the scene's vectors are in parts of the picture
    parameters->Set(NVSDK_NGX_Parameter_MV_Scale_Y, float(height));
    parameters->Set(NVSDK_NGX_Parameter_Reset, 0);
    parameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, width);
    parameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, height);
    using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
    Good(Entry<EvaluateFn>("NVSDK_NGX_D3D11_EvaluateFeature")(context, handle, parameters, nullptr), "NGX 11 evaluate");
  }
};

struct App11 final : App {
  bool dlss = false, probe = false;  // the game's own DLSS; only the start and end of NGX before it
  Ngx11 ngx;
  ComPtr<ID3D11Texture2D> color_tex, motion_tex, depth_tex, output_tex;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IDXGISwapChain1> chain;
  ComPtr<ID3D11VertexShader> scene_vs, full_vs;
  ComPtr<ID3D11PixelShader> scene_ps, post_ps;
  ComPtr<ID3D11Buffer> constants, per_draw[kDraws];
  ComPtr<ID3D11RenderTargetView> back, color_rtv, motion_rtv;
  ComPtr<ID3D11ShaderResourceView> color_srv;
  ComPtr<ID3D11DepthStencilView> depth_dsv;
  ComPtr<ID3D11RasterizerState> raster;
  void Targets() {
    ComPtr<ID3D11Texture2D> image;
    Check(chain->GetBuffer(0, IID_PPV_ARGS(&image)), "GetBuffer 11");
    Check(device->CreateRenderTargetView(image.Get(), nullptr, &back), "back buffer view");
    D3D11_TEXTURE2D_DESC d{width, height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> color, motion, depth;
    Check(device->CreateTexture2D(&d, nullptr, &color), "color");
    d.Format = DXGI_FORMAT_R16G16_FLOAT;
    Check(device->CreateTexture2D(&d, nullptr, &motion), "motion");
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    Check(device->CreateTexture2D(&d, nullptr, &depth), "depth");
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    Check(device->CreateDepthStencilView(depth.Get(), &dsv, &depth_dsv), "dsv");
    Check(device->CreateRenderTargetView(color.Get(), nullptr, &color_rtv), "color rtv");
    Check(device->CreateRenderTargetView(motion.Get(), nullptr, &motion_rtv), "motion rtv");
    Check(device->CreateShaderResourceView(color.Get(), nullptr, &color_srv), "color srv");
    if (!dlss) return;
    color_tex = color; motion_tex = motion; depth_tex = depth;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    Check(device->CreateTexture2D(&d, nullptr, &output_tex), "output");
    color_srv.Reset();
    Check(device->CreateShaderResourceView(output_tex.Get(), nullptr, &color_srv), "output srv");
    ngx.Create(context.Get(), width, height);
  }
  void Start() override {
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context),
          "D3D11CreateDevice");
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    Check(device.As(&dxgi), "IDXGIDevice");
    Check(dxgi->GetAdapter(&adapter), "GetAdapter");
    Check(adapter->GetParent(IID_PPV_ARGS(&factory)), "GetParent");
    const auto desc = ChainDesc(width, height);
    Check(factory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr, &chain), "swap chain 11");
    if (dlss || probe) {
      ComPtr<ID3D11Device> first;  // of its own, gone before the game's DLSS starts
      Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &first, nullptr, nullptr), "first device");
      ngx.Start(first.Get());
      ngx.End(first.Get());
      first.Reset();
      if (dlss) ngx.Start(device.Get());
    }
    const auto a = Compile("SceneVs", "vs_5_0"), b = Compile("ScenePs", "ps_5_0"), c = Compile("FullVs", "vs_5_0"),
               d = Compile("PostPs", "ps_5_0");
    Check(device->CreateVertexShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, &scene_vs), "vs");
    Check(device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &scene_ps), "ps");
    Check(device->CreateVertexShader(c->GetBufferPointer(), c->GetBufferSize(), nullptr, &full_vs), "vs");
    Check(device->CreatePixelShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &post_ps), "ps");
    D3D11_BUFFER_DESC cb{sizeof(Frame), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    Check(device->CreateBuffer(&cb, nullptr, &constants), "constants");
    for (UINT i = 0; i < kDraws; ++i) {
      const UINT first[4]{i * kPerDraw};
      const D3D11_SUBRESOURCE_DATA data{first, 0, 0};
      const D3D11_BUFFER_DESC d2{sizeof(first), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
      Check(device->CreateBuffer(&d2, &data, &per_draw[i]), "per draw");
    }
    D3D11_RASTERIZER_DESC r{};
    r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; r.DepthClipEnable = TRUE;
    Check(device->CreateRasterizerState(&r, &raster), "raster");
    Targets();
  }
  HRESULT Draw(const Frame& frame) override {
    D3D11_MAPPED_SUBRESOURCE map{};
    Check(context->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map), "map");
    std::memcpy(map.pData, &frame, sizeof(frame));
    context->Unmap(constants.Get(), 0);
    const float sky[4]{0.4f, 0.6f, 0.9f, 1}, zero[4]{};
    context->ClearRenderTargetView(color_rtv.Get(), sky);
    if (velocity) context->ClearRenderTargetView(motion_rtv.Get(), zero);
    context->ClearDepthStencilView(depth_dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
    const D3D11_VIEWPORT view{0, 0, float(width), float(height), 0, 1};
    context->RSSetViewports(1, &view);
    context->RSSetState(raster.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11RenderTargetView* targets[2]{color_rtv.Get(), motion_rtv.Get()};
    context->OMSetRenderTargets(velocity ? 2 : 1, targets, depth_dsv.Get());
    context->VSSetShader(scene_vs.Get(), nullptr, 0);
    context->PSSetShader(scene_ps.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, constants.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
    for (UINT i = 0; i < kDraws; ++i) {
      context->VSSetConstantBuffers(1, 1, per_draw[i].GetAddressOf());
      context->DrawInstanced(36, kPerDraw, 0, 0);
    }
    if (dlss) {
      context->OMSetRenderTargets(0, nullptr, nullptr);
      ngx.Evaluate(context.Get(), color_tex.Get(), depth_tex.Get(), motion_tex.Get(), output_tex.Get(), width, height);
      context->RSSetViewports(1, &view);
      context->RSSetState(raster.Get());
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
    }
    context->OMSetRenderTargets(1, back.GetAddressOf(), nullptr);
    context->VSSetShader(full_vs.Get(), nullptr, 0);
    context->PSSetShader(post_ps.Get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, color_srv.GetAddressOf());
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    return chain->Present(1, 0);
  }
  void Resize() override {
    context->ClearState();
    back.Reset(); color_rtv.Reset(); motion_rtv.Reset(); color_srv.Reset(); depth_dsv.Reset();
    context->Flush();
    Check(chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers 11");
    Targets();
  }
  HRESULT Removed() override { return device->GetDeviceRemovedReason(); }
  void Stop() override {
    context->ClearState();
    context->Flush();
    chain.Reset();
  }
};

struct App12 final : App {
  static constexpr UINT kFrames = 3;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<IDXGISwapChain3> chain;
  ComPtr<ID3D12CommandAllocator> allocators[kFrames];
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> scene, post;
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs, srvs;
  ComPtr<ID3D12Resource> buffers[kFrames], color, motion, depth, constants;
  ComPtr<ID3D12Fence> fence;
  UINT64 value = 0, done[kFrames]{};
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  UINT rtv_size = 0;
  unsigned char* mapped = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE Rtv(UINT i) {
    auto h = rtvs->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(i) * rtv_size;
    return h;
  }
  void Wait(UINT64 target) {
    if (fence->GetCompletedValue() >= target) return;
    Check(fence->SetEventOnCompletion(target, event), "event");
    WaitForSingleObject(event, INFINITE);
  }
  ComPtr<ID3D12Resource> Texture(DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE& clear) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> out;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, &clear, IID_PPV_ARGS(&out)), "texture");
    return out;
  }
  void Targets() {
    for (UINT i = 0; i < kFrames; ++i) {
      Check(chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])), "GetBuffer 12");
      device->CreateRenderTargetView(buffers[i].Get(), nullptr, Rtv(i));
    }
    const D3D12_CLEAR_VALUE sky{DXGI_FORMAT_R16G16B16A16_FLOAT, {{0.4f, 0.6f, 0.9f, 1}}}, zero{DXGI_FORMAT_R16G16_FLOAT, {}};
    D3D12_CLEAR_VALUE far_value{DXGI_FORMAT_D32_FLOAT, {}};
    far_value.DepthStencil.Depth = 1;
    color = Texture(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, sky);
    motion = Texture(DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, zero);
    depth = Texture(DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, far_value);
    device->CreateRenderTargetView(color.Get(), nullptr, Rtv(kFrames));
    device->CreateRenderTargetView(motion.Get(), nullptr, Rtv(kFrames + 1));
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
    device->CreateDepthStencilView(depth.Get(), &dsv, dsvs->GetCPUDescriptorHandleForHeapStart());
    device->CreateShaderResourceView(color.Get(), nullptr, srvs->GetCPUDescriptorHandleForHeapStart());
  }
  ComPtr<ID3D12PipelineState> Pipeline(const char* vs, const char* ps, bool scene_pass) {
    const auto v = Compile(vs, "vs_5_0"), p = Compile(ps, "ps_5_0");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get();
    d.VS = {v->GetBufferPointer(), v->GetBufferSize()};
    d.PS = {p->GetBufferPointer(), p->GetBufferSize()};
    for (auto& t : d.BlendState.RenderTarget) t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    if (scene_pass) {
      d.DepthStencilState.DepthEnable = TRUE;
      d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
      d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
      d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
      d.NumRenderTargets = velocity ? 2 : 1;
      d.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
      if (velocity) d.RTVFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
    } else {
      d.NumRenderTargets = 1;
      d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> out;
    Check(device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out)), "pipeline");
    return out;
  }
  void Start() override {
    ComPtr<IDXGIFactory4> factory;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
    Check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
    D3D12_COMMAND_QUEUE_DESC q{D3D12_COMMAND_LIST_TYPE_DIRECT};
    Check(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "queue");
    const auto desc = ChainDesc(width, height);
    ComPtr<IDXGISwapChain1> first;
    Check(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &first), "swap chain 12");
    Check(first.As(&chain), "IDXGISwapChain3");
    const auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, D3D12_DESCRIPTOR_HEAP_FLAGS flags, ComPtr<ID3D12DescriptorHeap>& out) {
      const D3D12_DESCRIPTOR_HEAP_DESC d{type, count, flags, 0};
      Check(device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&out)), "heap");
    };
    heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFrames + 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, rtvs);
    heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, dsvs);
    heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, srvs);
    rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[2].Constants = {1, 0, 1};
    const D3D12_ROOT_SIGNATURE_DESC rs{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    Check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "serialize");
    Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "root");
    scene = Pipeline("SceneVs", "ScenePs", true);
    post = Pipeline("FullVs", "PostPs", false);
    for (auto& a : allocators) Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "allocator");
    Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list)), "list");
    list->Close();
    Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC b{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 512 * kFrames, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    Check(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constants)), "cb");
    Check(constants->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "map");
    Targets();
  }
  void Move(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list->ResourceBarrier(1, &b);
  }
  HRESULT Draw(const Frame& frame) override {
    const UINT i = chain->GetCurrentBackBufferIndex();
    Wait(done[i]);
    std::memcpy(mapped + 512 * i, &frame, sizeof(frame));
    Check(allocators[i]->Reset(), "reset allocator");
    Check(list->Reset(allocators[i].Get(), scene.Get()), "reset list");
    list->SetGraphicsRootSignature(root.Get());
    list->SetDescriptorHeaps(1, srvs.GetAddressOf());
    list->SetGraphicsRootConstantBufferView(0, constants->GetGPUVirtualAddress() + 512 * i);
    list->SetGraphicsRootDescriptorTable(1, srvs->GetGPUDescriptorHandleForHeapStart());
    const D3D12_VIEWPORT view{0, 0, float(width), float(height), 0, 1};
    const D3D12_RECT rect{0, 0, LONG(width), LONG(height)};
    list->RSSetViewports(1, &view);
    list->RSSetScissorRects(1, &rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    Move(color.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (velocity) Move(motion.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float sky[4]{0.4f, 0.6f, 0.9f, 1}, zero[4]{};
    list->ClearRenderTargetView(Rtv(kFrames), sky, 0, nullptr);
    if (velocity) list->ClearRenderTargetView(Rtv(kFrames + 1), zero, 0, nullptr);
    const auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
    const D3D12_CPU_DESCRIPTOR_HANDLE targets[2]{Rtv(kFrames), Rtv(kFrames + 1)};
    list->OMSetRenderTargets(velocity ? 2 : 1, targets, FALSE, &dsv);
    for (UINT i = 0; i < kDraws; ++i) {
      list->SetGraphicsRoot32BitConstant(2, i * kPerDraw, 0);
      list->DrawInstanced(36, kPerDraw, 0, 0);
    }
    Move(color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (velocity) Move(motion.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Move(buffers[i].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto back = Rtv(i);
    list->OMSetRenderTargets(1, &back, FALSE, nullptr);
    list->SetPipelineState(post.Get());
    list->DrawInstanced(3, 1, 0, 0);
    Move(buffers[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    Check(list->Close(), "close");
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    const HRESULT hr = chain->Present(1, 0);
    Check(queue->Signal(fence.Get(), ++value), "signal");
    done[i] = value;
    return hr;
  }
  void Resize() override {
    Wait(value);
    for (auto& b : buffers) b.Reset();
    color.Reset(); motion.Reset(); depth.Reset();
    Check(chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers 12");
    Targets();
  }
  HRESULT Removed() override { return device->GetDeviceRemovedReason(); }
  void Stop() override {
    Wait(value);
    for (auto& b : buffers) b.Reset();
    chain.Reset();
  }
};
LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM a, LPARAM b) {
  if (m == WM_CLOSE) return 0;
  return DefWindowProcW(w, m, a, b);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) Fail("usage: scene_app <11|12> [seconds] [--velocity] [--resize]");
  const int api = std::atoi(argv[1]);
  double seconds = 10;
  bool velocity = false, resize = false, orderly = true, dlss11 = false, ngx11 = false;
  for (int i = 2; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--velocity")) velocity = true;
    else if (!std::strcmp(argv[i], "--resize")) resize = true;
    else if (!std::strcmp(argv[i], "--dlss11")) dlss11 = velocity = true;  // DirectX 11: the game's own DLSS, in every frame
    else if (!std::strcmp(argv[i], "--ngx11")) ngx11 = true;               // DirectX 11: it only starts and ends NGX
    else if (!std::strcmp(argv[i], "--abrupt")) orderly = false;  // ends without letting go of anything
    else seconds = std::atof(argv[i]);
  }
  AddVectoredExceptionHandler(0, &Crashed);
  WNDCLASSW c{};
  c.lpfnWndProc = &Proc;
  c.hInstance = GetModuleHandleW(nullptr);
  c.lpszClassName = L"scene_app";
  RegisterClassW(&c);
  static App11 app11;
  static App12 app12;
  app11.dlss = dlss11;
  app11.probe = ngx11;
  App& app = api == 11 ? static_cast<App&>(app11) : app12;
  app.velocity = velocity;
  RECT rect{0, 0, LONG(app.width), LONG(app.height)};
  AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  app.window = CreateWindowExW(WS_EX_TOPMOST, c.lpszClassName, L"scene_app", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60 + int(GetCurrentProcessId() % 16) * 40, 60 + int(GetCurrentProcessId() % 7) * 40, rect.right - rect.left,
                               rect.bottom - rect.top, nullptr, nullptr, c.hInstance, nullptr);
  SetForegroundWindow(app.window);
  assume_focus::Install(app.window);
  app.Start();
  const auto start = std::chrono::steady_clock::now();
  unsigned frames = 0;
  int resizes = 0;
  HRESULT last = S_OK;
  double before = 0;
  for (;;) {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (t >= seconds) break;
    if (resize && resizes < 2 && t > seconds * (resizes + 1) / 3) {
      ++resizes;
      app.width = resizes == 1 ? 1600 : 1280;
      app.height = resizes == 1 ? 900 : 720;
      RECT r{0, 0, LONG(app.width), LONG(app.height)};
      AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
      SetWindowPos(app.window, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
      app.Resize();
    }
    Frame frame{};
    XMStoreFloat4x4(&frame.vp, View(t, app.width, app.height));
    XMStoreFloat4x4(&frame.prev, View(before, app.width, app.height));
    frame.size[0] = float(app.width);
    frame.size[1] = float(app.height);
    before = t;
    last = app.Draw(frame);
    ++frames;
    if (FAILED(last)) break;
  }
  const HRESULT removed = app.Removed();
  std::printf("scene_app: frames %u, last present 0x%08lx, device 0x%08lx\n", frames, static_cast<unsigned long>(last),
              static_cast<unsigned long>(removed));
  std::fflush(stdout);
  if (orderly) {
    app.Stop();
    DestroyWindow(app.window);
  }
  ExitProcess(FAILED(last) || FAILED(removed) ? 1 : 0);
}
