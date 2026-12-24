// SPDX-License-Identifier: MIT
// 2.0.0: a game without any upscaler or frame generation, for scene_feed/: a field of cubes seen by a moving camera,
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
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <wrl/client.h>

#include <DirectXMath.h>
#include <chrono>
#include <thread>
#include <atomic>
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
cbuffer Frame : register(b0) { row_major float4x4 vp; row_major float4x4 prev; float4 size; float4 offset; };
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
  o.p.xy += offset.xy * o.p.w;  // the camera's sub-pixel jitter, which the vectors leave out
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
// An upscaler built into the engine as shaders of its own, with no DLL, in FSR 2's order: one pass measures the picture, the
// next makes its vectors from the scene's depth and vectors, the third builds the large image from those, and the last one
// sharpens it into the output.
constexpr char kUpscaler[] = R"(
cbuffer cbFSR2 : register(b0) {
  int2 iRenderSize; int2 iMaxRenderSize; int2 iDisplaySize; int2 iInputColorResourceDimensions; int2 iLumaMipDimensions;
  int iLumaMipLevelToUse; int iFrameIndex; float4 fDeviceToViewDepth; float2 fJitter; float2 fMotionVectorScale;
  float2 fDownscaleFactor;
};
Texture2D<float> r_input_depth : register(t0);
Texture2D<float2> r_input_motion_vectors : register(t1);
Texture2D<float4> r_input_color : register(t2);
Texture2D<float2> r_dilated_motion_vectors : register(t3);
Texture2D<float4> r_internal_upscaled_color : register(t4);
RWTexture2D<float2> rw_dilated_motion_vectors : register(u0);
RWTexture2D<float4> rw_internal_upscaled_color : register(u1);
RWTexture2D<float4> rw_upscaled_output : register(u2);
RWTexture2D<float2> rw_auto_exposure : register(u3);
SamplerState s_linear : register(s0);
[numthreads(64, 1, 1)] void MeasureCs(uint3 p : SV_DispatchThreadID) {
  if (!p.x) rw_auto_exposure[uint2(0, 0)] = dot(r_input_color.SampleLevel(s_linear, 0.5, 0).rgb, 0.33).xx;
}
[numthreads(8, 8, 1)] void DilateCs(uint3 p : SV_DispatchThreadID) {
  int2 best = p.xy; float near = 1;
  for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
    float d = r_input_depth[int2(p.xy) + int2(x, y)];
    if (d > 0 && d < near) { near = d; best = int2(p.xy) + int2(x, y); }
  }
  rw_dilated_motion_vectors[p.xy] = r_input_motion_vectors[best];
}
[numthreads(8, 8, 1)] void AccumulateCs(uint3 p : SV_DispatchThreadID) {
  float2 size; rw_internal_upscaled_color.GetDimensions(size.x, size.y);
  float2 uv = (p.xy + 0.5) / size;
  float4 now = r_input_color.SampleLevel(s_linear, uv + fJitter / float2(iRenderSize), 0);
  float2 m = r_dilated_motion_vectors.SampleLevel(s_linear, uv, 0);
  float edge = r_input_depth.SampleLevel(s_linear, uv, 0);
  float4 old = r_internal_upscaled_color.SampleLevel(s_linear, uv - m, 0);
  rw_internal_upscaled_color[p.xy] = lerp(old, now, edge < 1 ? 0.5 : 1);
}
// FSR 1: the game's own temporal anti-aliasing at the scene's size, and that picture made large from itself alone.
[numthreads(8, 8, 1)] void TemporalCs(uint3 p : SV_DispatchThreadID) {
  float2 uv = (p.xy + 0.5) / float2(iRenderSize);
  float4 now = r_input_color.SampleLevel(s_linear, uv + fJitter / float2(iRenderSize), 0);
  float2 m = r_input_motion_vectors.SampleLevel(s_linear, uv, 0);
  float4 old = r_internal_upscaled_color.SampleLevel(s_linear, uv - m, 0);
  rw_internal_upscaled_color[p.xy] = lerp(old, now, r_input_depth[p.xy] < 1 ? 0.1 : 1);
}
[numthreads(64, 1, 1)] void EnlargeCs(uint3 group : SV_GroupID, uint i : SV_GroupIndex) {
  uint2 p = group.xy * 16 + uint2(i % 8, i / 8);
  for (uint k = 0; k < 4; ++k) {
    uint2 at = p + uint2(k & 1, k >> 1) * 8;
    rw_upscaled_output[at] = r_internal_upscaled_color.SampleLevel(s_linear, (at + 0.5) / float2(iDisplaySize), 0);
  }
}
[numthreads(64, 1, 1)] void SharpenCs(uint3 group : SV_GroupID, uint i : SV_GroupIndex) {
  uint2 p = group.xy * 16 + uint2(i % 8, i / 8);
  for (uint k = 0; k < 4; ++k) { uint2 at = p + uint2(k & 1, k >> 1) * 8; rw_upscaled_output[at] = r_internal_upscaled_color[at]; }
}
)";
ComPtr<ID3DBlob> CompileUpscaler(const char* entry) {
  ComPtr<ID3DBlob> code;
  Check(D3DCompile(kUpscaler, sizeof(kUpscaler) - 1, nullptr, nullptr, nullptr, entry, "cs_5_0", 0, 0, &code, nullptr), entry);
  return code;
}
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
  float size[4], offset[4];
};
float Halton(UINT index, UINT base) {
  float f = 1, r = 0;
  for (; index; index /= base) r += (f /= float(base)) * float(index % base);
  return r;
}
constexpr UINT kDraws = 320, kPerDraw = 3;  // a game draws its scene in many calls
XMMATRIX View(double t, UINT w, UINT h) {
  const float x = float(std::sin(t * 1.5) * 6), yaw = float(std::sin(t * 1.3) * 0.8);
  const XMVECTOR eye = XMVectorSet(x, 1.5f, -6, 1), dir = XMVectorSet(std::sin(yaw), -0.08f, std::cos(yaw), 0);
  return XMMatrixLookToLH(eye, dir, XMVectorSet(0, 1, 0, 0)) * XMMatrixPerspectiveFovLH(1.05f, float(w) / float(h), 0.1f, 500);
}

struct App {
  bool velocity = false;
  bool fsr2 = false;  // DirectX 12: the scene at two thirds, made large by an upscaler built into the app
  bool fsr1 = false;  // with fsr2: that upscaler is the app's own anti-aliasing and FSR 1's two passes
  HWND window = nullptr;
  UINT width = 1280, height = 720;
  virtual ~App() = default;
  virtual void Start() = 0;
  virtual HRESULT Draw(const Frame& frame) = 0;
  virtual void Resize() = 0;
  virtual void Choose() {}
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
  bool old = false;  // by the interface of 2021, as Rise of the Tomb Raider: by number, one block of parameters for the process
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
    if (old) {
      using InitExt = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D11Device*, NVSDK_NGX_Version, const void*);
      static wchar_t none[2]{};
      const void* common[3]{nullptr, nullptr, none};
      Good(Entry<InitExt>("NVSDK_NGX_D3D11_Init_Ext")(100201611, L".", device, NVSDK_NGX_Version(0x13), common), "NGX 11 old init");
      Good(Entry<NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**)>("NVSDK_NGX_D3D11_GetParameters")(&parameters), "NGX 11 old parameters");
      return;
    }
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
  void Create(ID3D11DeviceContext* context, UINT width, UINT height, UINT out_width, UINT out_height) {
    if (handle) Good(Entry<NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*)>("NVSDK_NGX_D3D11_ReleaseFeature")(handle), "NGX 11 release");
    handle = nullptr;
    parameters->Set(NVSDK_NGX_Parameter_Width, width);
    parameters->Set(NVSDK_NGX_Parameter_Height, height);
    parameters->Set(NVSDK_NGX_Parameter_OutWidth, out_width);
    parameters->Set(NVSDK_NGX_Parameter_OutHeight, out_height);
    parameters->Set(NVSDK_NGX_Parameter_PerfQualityValue, int(width == out_width ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxQuality));
    parameters->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, int(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | (old ? 0 : NVSDK_NGX_DLSS_Feature_Flags_AutoExposure)));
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
  bool low = false;                  // the scene drawn at two thirds of the size, for DLSS to upscale
  bool active = false;               // DLSS chosen in the menu; `late` turns it on a third of the way in
  UINT rw = 0, rh = 0;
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
    rw = active && low ? width * 2 / 3 : width;
    rh = active && low ? height * 2 / 3 : height;
    D3D11_TEXTURE2D_DESC d{rw, rh, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> color, motion, depth;
    Check(device->CreateTexture2D(&d, nullptr, &color), "color");
    d.Format = wide ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R16G16_FLOAT;
    Check(device->CreateTexture2D(&d, nullptr, &motion), "motion");
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    Check(device->CreateTexture2D(&d, nullptr, &depth), "depth");
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    Check(device->CreateDepthStencilView(depth.Get(), &dsv, &depth_dsv), "dsv");
    if (turns) {
      ComPtr<ID3D11Texture2D> more;
      Check(device->CreateTexture2D(&d, nullptr, &more), "second depth");
      Check(device->CreateDepthStencilView(more.Get(), &dsv, resting.ReleaseAndGetAddressOf()), "second dsv");
    }
    Check(device->CreateRenderTargetView(color.Get(), nullptr, &color_rtv), "color rtv");
    Check(device->CreateRenderTargetView(motion.Get(), nullptr, &motion_rtv), "motion rtv");
    Check(device->CreateShaderResourceView(color.Get(), nullptr, &color_srv), "color srv");
    if (!active) return;
    color_tex = color; motion_tex = motion; depth_tex = depth;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    d.Width = width; d.Height = height;
    Check(device->CreateTexture2D(&d, nullptr, &output_tex), "output");
    color_srv.Reset();
    Check(device->CreateShaderResourceView(output_tex.Get(), nullptr, &color_srv), "output srv");
    ngx.Create(context.Get(), rw, rh, width, height);
  }
  bool chosen = false, wide = false, second = false, turns = false;
  ComPtr<ID3D11DepthStencilView> resting;  // with --turns: the scene goes into one depth and, the next frame, into the other
  ComPtr<ID3D11Device> other;  // with --second: a device that draws nothing, there for as long as the game's
  void Probe() {  // what the options menu asks: on a device of its own, gone before the game's DLSS starts
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> first;
    Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &first, nullptr, nullptr), "first device");
    ngx.Start(first.Get());
    ngx.End(first.Get());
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
    if (second)
      Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &other, nullptr, nullptr), "second device");
    if (dlss || probe) {
      Probe();
      if (dlss && active) ngx.Start(device.Get());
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
    if (turns) std::swap(depth_dsv, resting);
    context->ClearDepthStencilView(depth_dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
    const D3D11_VIEWPORT view{0, 0, float(width), float(height), 0, 1}, scene_view{0, 0, float(rw), float(rh), 0, 1};
    context->RSSetViewports(1, &scene_view);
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
    if (active) {
      context->OMSetRenderTargets(0, nullptr, nullptr);
      ngx.Evaluate(context.Get(), color_tex.Get(), depth_tex.Get(), motion_tex.Get(), output_tex.Get(), rw, rh);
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
  void Choose() override {  // DLSS picked in the menu: the scene's targets are made again, the chain stays
    if ((!dlss && !probe) || active || chosen) return;
    chosen = true;
    Probe();
    if (!dlss) return;
    active = true;
    ngx.Start(device.Get());
    context->ClearState();
    back.Reset(); color_rtv.Reset(); motion_rtv.Reset(); color_srv.Reset(); depth_dsv.Reset();
    Targets();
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
  static constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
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
  UINT scene_width = 0, scene_height = 0;
  ComPtr<ID3D12RootSignature> up_root;
  ComPtr<ID3D12PipelineState> up_pass[4];
  ComPtr<ID3D12Resource> dilated, upscaled[2], sharpened, exposure;
  UINT turn = 0, up_frame = 0;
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
  ComPtr<ID3D12Resource> Image(UINT w, UINT h, DXGI_FORMAT format) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> out;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&out)), "image");
    return out;
  }
  // The upscaler's textures, and for each of its two turns five to read and four to write.
  void SpatialUpscaler() {
    for (auto& image : upscaled) image = Image(scene_width, scene_height, DXGI_FORMAT_R16G16B16A16_FLOAT);
    dilated = Image(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT);  // the large image, before its sharpening
    sharpened = Image(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT);
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto at = srvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(sharpened.Get(), nullptr, at);
    D3D12_SHADER_RESOURCE_VIEW_DESC far_view{DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    far_view.Texture2D.MipLevels = 1;
    const auto table = [&](std::initializer_list<ID3D12Resource*> reads, ID3D12Resource* write) {
      for (auto* r : reads) { at.ptr += step; device->CreateShaderResourceView(r, r == depth.Get() ? &far_view : nullptr, at); }
      for (UINT k = 0; k < 4; ++k) { at.ptr += step; device->CreateUnorderedAccessView(write, nullptr, nullptr, at); }
    };
    for (UINT t = 0; t < 2; ++t) table({depth.Get(), motion.Get(), color.Get(), color.Get(), upscaled[t ^ 1].Get()}, upscaled[t].Get());
    for (UINT t = 0; t < 2; ++t) { auto* const r = upscaled[t].Get(); table({r, r, r, r, r}, dilated.Get()); }
    auto* const large = dilated.Get();
    table({large, large, large, large, large}, sharpened.Get());
  }
  void Upscaler() {
    if (fsr1) return SpatialUpscaler();
    dilated = Image(scene_width, scene_height, DXGI_FORMAT_R16G16_FLOAT);
    for (auto& image : upscaled) image = Image(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT);
    sharpened = Image(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT);
    exposure = Image(1, 1, DXGI_FORMAT_R16G16_FLOAT);
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto at = srvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(sharpened.Get(), nullptr, at);
    for (UINT t = 0; t < 2; ++t) {
      D3D12_SHADER_RESOURCE_VIEW_DESC far_view{DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
      far_view.Texture2D.MipLevels = 1;
      ID3D12Resource* const reads[]{depth.Get(), motion.Get(), color.Get(), dilated.Get(), upscaled[t ^ 1].Get()};
      for (auto* r : reads) { at.ptr += step; device->CreateShaderResourceView(r, r == depth.Get() ? &far_view : nullptr, at); }
      ID3D12Resource* const writes[]{dilated.Get(), upscaled[t].Get(), sharpened.Get(), exposure.Get()};
      for (auto* r : writes) { at.ptr += step; device->CreateUnorderedAccessView(r, nullptr, nullptr, at); }
      // The last pass reads what the one before it wrote: a table of its own.
      for (UINT k = 0; k < 5; ++k) { at.ptr += step; device->CreateShaderResourceView(upscaled[t].Get(), nullptr, at); }
      for (UINT k = 0; k < 4; ++k) { at.ptr += step; device->CreateUnorderedAccessView(sharpened.Get(), nullptr, nullptr, at); }
    }
  }
  void StartUpscaler() {
    D3D12_DESCRIPTOR_RANGE ranges[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 5}};
    D3D12_ROOT_PARAMETER table[2]{};
    table[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table[0].DescriptorTable = {2, ranges};
    table[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    D3D12_STATIC_SAMPLER_DESC linear{D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                     D3D12_TEXTURE_ADDRESS_MODE_CLAMP};
    const D3D12_ROOT_SIGNATURE_DESC rs{2, table, 1, &linear, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    Check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "serialize the upscaler's");
    Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&up_root)), "the upscaler's root");
    const char* const entries[4]{fsr1 ? "TemporalCs" : "DilateCs", fsr1 ? "EnlargeCs" : "AccumulateCs", "SharpenCs", "MeasureCs"};
    for (UINT k = 0; k < 4; ++k) {
      const auto code = CompileUpscaler(entries[k]);
      D3D12_COMPUTE_PIPELINE_STATE_DESC d{up_root.Get(), {code->GetBufferPointer(), code->GetBufferSize()}};
      Check(device->CreateComputePipelineState(&d, IID_PPV_ARGS(&up_pass[k])), entries[k]);
    }
  }
  void Upscale(D3D12_GPU_VIRTUAL_ADDRESS numbers) {
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto pass = [&](UINT k, UINT table, ID3D12Resource* out, UINT w, UINT h, UINT side = 8) {
      Move(out, kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->SetPipelineState(up_pass[k].Get());
      auto at = srvs->GetGPUDescriptorHandleForHeapStart();
      at.ptr += UINT64(1 + table * 9) * step;
      list->SetComputeRootDescriptorTable(0, at);
      list->Dispatch((w + side - 1) / side, (h + side - 1) / side, 1);
      Move(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    };
    Move(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->SetComputeRootSignature(up_root.Get());
    list->SetComputeRootConstantBufferView(1, numbers);
    if (fsr1) {
      pass(0, turn, upscaled[turn].Get(), scene_width, scene_height);
      pass(1, 2 + turn, dilated.Get(), width, height, 16);
      pass(2, 4, sharpened.Get(), width, height, 16);
    } else {
      pass(3, turn * 2, exposure.Get(), 1, 1);
      pass(0, turn * 2, dilated.Get(), scene_width, scene_height);
      pass(1, turn * 2, upscaled[turn].Get(), width, height);
      pass(2, turn * 2 + 1, sharpened.Get(), width, height, 16);
    }
    Move(depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    turn ^= 1;
  }
  ComPtr<ID3D12Resource> Texture(DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE& clear) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, scene_width, scene_height, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> out;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, &clear, IID_PPV_ARGS(&out)), "texture");
    return out;
  }
  void Targets() {
    scene_width = fsr2 ? width * 2 / 3 : width;
    scene_height = fsr2 ? height * 2 / 3 : height;
    for (UINT i = 0; i < kFrames; ++i) {
      Check(chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])), "GetBuffer 12");
      device->CreateRenderTargetView(buffers[i].Get(), nullptr, Rtv(i));
    }
    const D3D12_CLEAR_VALUE sky{DXGI_FORMAT_R16G16B16A16_FLOAT, {{0.4f, 0.6f, 0.9f, 1}}}, zero{DXGI_FORMAT_R16G16_FLOAT, {}};
    D3D12_CLEAR_VALUE far_value{DXGI_FORMAT_D32_FLOAT, {}};
    far_value.DepthStencil.Depth = 1;
    color = Texture(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead, sky);
    motion = Texture(DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kRead, zero);
    depth = Texture(DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, far_value);
    device->CreateRenderTargetView(color.Get(), nullptr, Rtv(kFrames));
    device->CreateRenderTargetView(motion.Get(), nullptr, Rtv(kFrames + 1));
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
    device->CreateDepthStencilView(depth.Get(), &dsv, dsvs->GetCPUDescriptorHandleForHeapStart());
    if (fsr2) Upscaler();
    else device->CreateShaderResourceView(color.Get(), nullptr, srvs->GetCPUDescriptorHandleForHeapStart());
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
    heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 46, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, srvs);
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
    if (fsr2) StartUpscaler();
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
    Frame shown = frame;
    if (fsr2) {  // FSR 2's own offsets, given to the camera and told to the upscaler
      const UINT step = up_frame++ % 18 + 1;
      const float x = Halton(step, 2) - 0.5f, y = Halton(step, 3) - 0.5f, w = float(scene_width), h = float(scene_height);
      shown.offset[0] = 2 * x / w;
      shown.offset[1] = -2 * y / h;
      const int sizes[12]{int(scene_width), int(scene_height), int(scene_width), int(scene_height), int(width), int(height),
                          int(scene_width), int(scene_height), int(scene_width / 32), int(scene_height / 32), 4, int(up_frame)};
      const float rest[10]{0, 0, 0, 0, x, y, -1, -1, w / float(width), h / float(height)};  // its vectors: from the frame before to this one
      std::memcpy(mapped + 512 * i + 256, sizes, sizeof(sizes));
      std::memcpy(mapped + 512 * i + 256 + sizeof(sizes), rest, sizeof(rest));
    }
    std::memcpy(mapped + 512 * i, &shown, sizeof(shown));
    Check(allocators[i]->Reset(), "reset allocator");
    Check(list->Reset(allocators[i].Get(), scene.Get()), "reset list");
    list->SetGraphicsRootSignature(root.Get());
    list->SetDescriptorHeaps(1, srvs.GetAddressOf());
    list->SetGraphicsRootConstantBufferView(0, constants->GetGPUVirtualAddress() + 512 * i);
    list->SetGraphicsRootDescriptorTable(1, srvs->GetGPUDescriptorHandleForHeapStart());
    const D3D12_VIEWPORT view{0, 0, float(scene_width), float(scene_height), 0, 1}, whole{0, 0, float(width), float(height), 0, 1};
    const D3D12_RECT rect{0, 0, LONG(width), LONG(height)};
    list->RSSetViewports(1, &view);
    list->RSSetScissorRects(1, &rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    Move(color.Get(), kRead, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (velocity) Move(motion.Get(), kRead, D3D12_RESOURCE_STATE_RENDER_TARGET);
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
    Move(color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kRead);
    if (velocity) Move(motion.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kRead);
    if (fsr2) Upscale(constants->GetGPUVirtualAddress() + 512 * i + 256);
    list->RSSetViewports(1, &whole);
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
// What reaches the screen, after everything the addon does to it: a black or a stopped picture.
struct Screen {
  static constexpr int kSide = 48, kApart = 8;
  unsigned looks = 0, black = 0, frozen = 0, covered = 0;
  unsigned at = 0;
  uint64_t last = 0;
  HDC memory = CreateCompatibleDC(nullptr);
  HBITMAP bitmap = nullptr;
  DWORD* pixels = nullptr;
  void Look(HWND window) {
    if (!bitmap) {
      BITMAPINFO info{{sizeof(BITMAPINFOHEADER), kSide * kApart, -kSide, 1, 32, BI_RGB}};
      bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0);
      SelectObject(memory, bitmap);
    }
    RECT r{};
    GetClientRect(window, &r);
    POINT at{r.right / 2 - kSide * kApart / 2, r.bottom / 2};
    ClientToScreen(window, &at);
    // Another window over it is not this app's picture.
    if (WindowFromPoint({at.x + kSide * kApart / 2, at.y + kSide / 2}) != window || WindowFromPoint(at) != window) return void(++covered);
    HDC desktop = GetDC(nullptr);
    BitBlt(memory, 0, 0, kSide * kApart, kSide, desktop, at.x, at.y, SRCCOPY);
    ReleaseDC(nullptr, desktop);
    GdiFlush();
    uint64_t sum = 0, hash = 1469598103934665603ull;
    for (int i = 0; i < kSide * kSide * kApart; ++i) {
      const DWORD c = pixels[i] & 0xffffff;
      sum += (c & 255) + (c >> 8 & 255) + (c >> 16);
      hash = (hash ^ c) * 1099511628211ull;
    }
    ++looks;
    if (sum / (kSide * kSide * kApart) < 12) ++black;
    if (hash == last && !frozen++) this->at = looks;
    last = hash;
  }
};
// --panel: Ctrl+\ opens MFG Unlock's panel and closes it, by messages posted to this window (nobody's keyboard is touched).
// A key is sent before it, while it is open and after it: the game sees the first and the last.
struct Panel {
  int step = 0, seen[3]{};
  bool grab = false;  // --grab: a game that reads the mouse raw, without its messages, and holds the cursor in the middle
  int raw = 0;        // buttons the game saw while the panel was open
  // --di: a game that holds the mouse for itself, through DirectInput
  ComPtr<IDirectInputDevice8W> device;
  int moved = 0, lost = 0;  // readings with something in them while the panel was open; failed ones after it
  void Hold(HWND w) {
    static constexpr GUID kMouse{0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
    static constexpr GUID kInput{0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};  // IDirectInput8W
    static constexpr GUID kAxis[]{{0xA36D02E0, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}},
                                  {0xA36D02E1, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}}};
    static DIOBJECTDATAFORMAT objects[]{{&kAxis[0], 0, DIDFT_AXIS | DIDFT_ANYINSTANCE, 0}, {&kAxis[1], 4, DIDFT_AXIS | DIDFT_ANYINSTANCE, 0},
                                        {nullptr, 12, DIDFT_BUTTON | DIDFT_ANYINSTANCE, 0}};
    const DIDATAFORMAT format{sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_RELAXIS, sizeof(DIMOUSESTATE), 3, objects};
    const auto create = reinterpret_cast<decltype(&DirectInput8Create)>(GetProcAddress(LoadLibraryW(L"dinput8.dll"), "DirectInput8Create"));
    ComPtr<IDirectInput8W> input;
    if (FAILED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, kInput, reinterpret_cast<void**>(input.GetAddressOf()), nullptr)) ||
        FAILED(input->CreateDevice(kMouse, &device, nullptr)) || FAILED(device->SetDataFormat(&format)) ||
        FAILED(device->SetCooperativeLevel(w, DISCL_EXCLUSIVE | DISCL_FOREGROUND)))
      Fail("DirectInput");
    grab = true;
  }
  void Read() {
    DIMOUSESTATE state{};
    HRESULT hr = device->GetDeviceState(sizeof(state), &state);
    if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
      device->Acquire();
      hr = device->GetDeviceState(sizeof(state), &state);
    }
    if (step >= 5 && step < 11 && SUCCEEDED(hr) && (state.lX || state.lY || state.rgbButtons[0])) ++moved;
    if (step >= 14 && FAILED(hr)) ++lost;
  }
  // --freeze: the mouse is held in a way nobody can undo from outside: the cursor stands still and no message comes, only the
  // device itself says anything. For the second the panel's click takes.
  bool freeze = false;
  static inline std::atomic<bool> frozen{false};
  static LRESULT CALLBACK Swallow(int code, WPARAM a, LPARAM b) { return code == HC_ACTION && frozen ? 1 : CallNextHookEx(nullptr, code, a, b); }
  void Freeze() {
    grab = freeze = true;
    std::thread([] {
      SetWindowsHookExW(WH_MOUSE_LL, &Swallow, GetModuleHandleW(nullptr), 0);
      for (MSG m; GetMessageW(&m, nullptr, 0, 0) > 0;) DispatchMessageW(&m);
    }).detach();
  }
  static void Nudge(int x, int y) {  // pixels, by the device
    int speed = 10;
    SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0);
    const double pace = speed <= 2 ? speed / 32. : speed <= 10 ? (speed - 2) / 8. : 1 + (speed - 10) / 4.;
    INPUT input{INPUT_MOUSE};
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    input.mi.dx = LONG(std::lround(x / pace));
    input.mi.dy = LONG(std::lround(y / pace));
    SendInput(1, &input, sizeof(input));
  }
  bool osd = false;  // --osd: Shift+F10 instead of the panel's shortcut, and its picture
  POINT back{};
  static void Mouse(DWORD flags, POINT at = {}) {
    INPUT input{INPUT_MOUSE};
    input.mi.dwFlags = flags;
    if (flags & MOUSEEVENTF_MOVE) {
      input.mi.dwFlags |= MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
      input.mi.dx = LONG((at.x - GetSystemMetrics(SM_XVIRTUALSCREEN)) * 65536LL / GetSystemMetrics(SM_CXVIRTUALSCREEN)) + 1;
      input.mi.dy = LONG((at.y - GetSystemMetrics(SM_YVIRTUALSCREEN)) * 65536LL / GetSystemMetrics(SM_CYVIRTUALSCREEN)) + 1;
    }
    SendInput(1, &input, sizeof(input));
  }
  void Grab(HWND w) {
    grab = true;
    const RAWINPUTDEVICE device{1, 2, RIDEV_NOLEGACY, w};
    RegisterRawInputDevices(&device, 1, sizeof(device));
  }
  void Raw(LPARAM from) {
    RAWINPUT data{};
    UINT size = sizeof(data);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(from), RID_INPUT, &data, &size, sizeof(data.header)) != UINT(-1) && data.header.dwType == RIM_TYPEMOUSE &&
        data.data.mouse.usButtonFlags != 0) ++raw;
  }
  static void Key(HWND w, WPARAM key, bool down) { PostMessageW(w, down ? WM_KEYDOWN : WM_KEYUP, key, down ? 1 : LPARAM(0xC0000001)); }
  void Shortcut(HWND w, bool down) {
    if (osd) {
      if (down) Key(w, VK_SHIFT, true);
      PostMessageW(w, down ? WM_SYSKEYDOWN : WM_SYSKEYUP, VK_F10, down ? 1 : LPARAM(0xC0000001));
      if (!down) Key(w, VK_SHIFT, false);
      return;
    }
    if (down) Key(w, VK_CONTROL, true);
    Key(w, VK_OEM_5, down);
    if (!down) Key(w, VK_CONTROL, false);
  }
  static void Picture(HWND w) {  // the window as it is on the screen: panel.bmp
    RECT r{};
    GetClientRect(w, &r);
    POINT at{};
    ClientToScreen(w, &at);
    const HDC screen = GetDC(nullptr), memory = CreateCompatibleDC(screen);
    BITMAPINFO info{{sizeof(BITMAPINFOHEADER), r.right, -r.bottom, 1, 32}};
    void* bits = nullptr;
    const HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    SelectObject(memory, bitmap);
    BitBlt(memory, 0, 0, r.right, r.bottom, screen, at.x, at.y, SRCCOPY);
    const DWORD size = DWORD(r.right * r.bottom * 4);
    const BITMAPFILEHEADER header{0x4D42, 54 + size, 0, 0, 54};
    FILE* f = nullptr;
    if (!fopen_s(&f, "panel.bmp", "wb")) {
      std::fwrite(&header, sizeof(header), 1, f);
      std::fwrite(&info.bmiHeader, 40, 1, f);
      std::fwrite(bits, size, 1, f);
      std::fclose(f);
    }
    DeleteDC(memory);
    DeleteObject(bitmap);
    ReleaseDC(nullptr, screen);
  }
  void Run(HWND w, double now, double from) {
    const struct { double at; int what; } plan[] = {{0, 1}, {.3, 2}, {.5, 3}, {.7, 4}, {1.9, 7}, {2, 8}, {2.2, 9}, {2.4, 10}, {3, 1}, {3.3, 2}, {3.6, 5}, {4, 3}, {4.2, 4}, {5.5, 1}, {5.8, 2}, {6, 6}};
    if (device) Read();
    if (grab && !device && !freeze && step >= 7 && step < 11) {  // in the middle of the window, every frame, as long as the panel's click takes
      POINT middle{640, 360};
      ClientToScreen(w, &middle);
      SetPhysicalCursorPos(middle.x, middle.y);
    }
    if (step >= int(std::size(plan)) || now < from + plan[step].at) return;
    switch (plan[step++].what) {
      case 1:
        Key(w, 'A', true);
        if (freeze && step == 1) {
          GetPhysicalCursorPos(&back);
          POINT middle{640, 360};
          ClientToScreen(w, &middle);
          Mouse(MOUSEEVENTF_MOVE, middle);
        }
        break;
      case 2: Key(w, 'A', false); break;
      case 3: Shortcut(w, true); break;
      case 4: Shortcut(w, false); break;
      case 5: Picture(w); frozen = false; if (grab) Mouse(MOUSEEVENTF_MOVE, back); break;
      case 6: std::printf("panel: presses the game saw before, open, after: %d %d %d; clicks %d, DirectInput moved %d lost %d\n", seen[0], seen[1], seen[2], raw, moved, lost); break;
      case 7: if (freeze) frozen = true; else GetPhysicalCursorPos(&back); break;
      case 8: {  // the panel's second page
        POINT at{421, 209};
        ClientToScreen(w, &at);
        if (freeze) Nudge(421 - 640, 209 - 360);
        else if (grab) Mouse(MOUSEEVENTF_MOVE, at);
        break;
      }
      case 9: if (grab) Mouse(MOUSEEVENTF_LEFTDOWN); break;
      case 10: if (grab) Mouse(MOUSEEVENTF_LEFTUP); break;
    }
  }
  void Press() { ++seen[step < 5 ? 0 : step < 14 ? 1 : 2]; }
} panel_test;
LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM a, LPARAM b) {
  if (m == WM_KEYDOWN && a == 'A') panel_test.Press();
  if (m == WM_INPUT) panel_test.Raw(b);
  if ((m == WM_SYSKEYDOWN || m == WM_SYSKEYUP) && a == VK_F10) return 0;  // or it opens the window's menu, and waits there
  if (m == WM_CLOSE) return 0;
  return DefWindowProcW(w, m, a, b);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) Fail("usage: scene_app <11|12> [seconds] [--velocity] [--resize]");
  const int api = std::atoi(argv[1]);
  double seconds = 10;
  bool velocity = false, resize = false, orderly = true, dlss11 = false, ngx11 = false, low = false, late = false, old = false, wide = false, fsr2 = false, fsr1 = false, second = false, panel = false, grab = false, hold = false, turns = false, still = false;
  for (int i = 2; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--velocity")) velocity = true;
    else if (!std::strcmp(argv[i], "--mod")) LoadLibraryW(L"stuck_mod.dll");  // a mod that waits for the game to run
    else if (!std::strcmp(argv[i], "--resize")) resize = true;
    else if (!std::strcmp(argv[i], "--still")) still = true;                // the camera stands
    else if (!std::strcmp(argv[i], "--fsr2")) fsr2 = velocity = true;       // DirectX 12: an upscaler built into the app
    else if (!std::strcmp(argv[i], "--fsr1")) fsr1 = fsr2 = velocity = true;  // the same, with FSR 1 after the app's own anti-aliasing
    else if (!std::strcmp(argv[i], "--dlss11")) dlss11 = velocity = true;  // DirectX 11: the game's own DLSS, in every frame
    else if (!std::strcmp(argv[i], "--ngx11")) ngx11 = true;               // DirectX 11: it only starts and ends NGX
    else if (!std::strcmp(argv[i], "--low")) low = true;                    // with --dlss11: it upscales
    else if (!std::strcmp(argv[i], "--wide")) wide = true;                  // with --dlss11: vectors of two 32-bit floats
    else if (!std::strcmp(argv[i], "--old")) old = true;                    // with --dlss11: NGX's interface of 2021
    else if (!std::strcmp(argv[i], "--late")) late = true;                  // with --dlss11: turned on a third of the way in
    else if (!std::strcmp(argv[i], "--panel")) panel = true;                // MFG Unlock's panel, 7 seconds before the end
    else if (!std::strcmp(argv[i], "--grab")) grab = true;                  // with --panel: and the mouse, as a shooter reads it
    else if (!std::strcmp(argv[i], "--di")) hold = true;                    // with --panel: and the mouse, held through DirectInput
    else if (!std::strcmp(argv[i], "--freeze")) panel_test.Freeze();        // with --panel: and the mouse, held where nobody lets go of it
    else if (!std::strcmp(argv[i], "--osd")) panel = panel_test.osd = true;  // the performance overlay's shortcut
    else if (!std::strcmp(argv[i], "--turns")) turns = true;                // DirectX 11: two depth targets, a frame into each
    else if (!std::strcmp(argv[i], "--second")) second = true;              // DirectX 11: another device beside the game's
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
  app11.wide = wide;
  app11.second = second;
  app11.turns = turns;
  app11.probe = ngx11;
  app11.low = low;
  app11.ngx.old = old;
  app11.active = dlss11 && !late;
  App& app = api == 11 ? static_cast<App&>(app11) : app12;
  app.velocity = velocity;
  app.fsr2 = fsr2;
  app.fsr1 = fsr1;
  RECT rect{0, 0, LONG(app.width), LONG(app.height)};
  AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  app.window = CreateWindowExW(WS_EX_TOPMOST, c.lpszClassName, L"scene_app", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60 + int(GetCurrentProcessId() % 16) * 40, 60 + int(GetCurrentProcessId() % 7) * 40, rect.right - rect.left,
                               rect.bottom - rect.top, nullptr, nullptr, c.hInstance, nullptr);
  SetForegroundWindow(app.window);
  assume_focus::Install(app.window);
  if (grab) panel_test.Grab(app.window);
  if (hold) panel_test.Hold(app.window);
  app.Start();
  const auto start = std::chrono::steady_clock::now();
  unsigned frames = 0;
  Screen screen;
  int resizes = 0;
  HRESULT last = S_OK;
  double before = 0;
  for (;;) {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    if (panel) panel_test.Run(app.window, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), seconds - 7);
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
    if (late && t > seconds / 3) app.Choose();
    if (frames % 40 == 39) screen.Look(app.window);
    Frame frame{};
    XMStoreFloat4x4(&frame.vp, View(still ? 2 : t, app.width, app.height));
    XMStoreFloat4x4(&frame.prev, View(still ? 2 : before, app.width, app.height));
    frame.size[0] = float(app.width);
    frame.size[1] = float(app.height);
    before = t;
    last = app.Draw(frame);
    if (++frames == 1)
      if (const HANDLE running = OpenEventW(EVENT_MODIFY_STATE, FALSE, (L"scene_app_running_" + std::to_wstring(GetCurrentProcessId())).c_str()))
        SetEvent(running);
    if (FAILED(last)) break;
  }
  const HRESULT removed = app.Removed();
  std::printf("scene_app: frames %u, last present 0x%08lx, device 0x%08lx\n", frames, static_cast<unsigned long>(last),
              static_cast<unsigned long>(removed));
  std::printf("scene_app: screen looks %u, black %u, frozen %u, covered %u, stopped at look %u\n", screen.looks, screen.black, screen.frozen, screen.covered, screen.at);
  std::fflush(stdout);
  if (orderly) {
    app.Stop();
    DestroyWindow(app.window);
  }
  ExitProcess(FAILED(last) || FAILED(removed) ? 1 : 0);
}
