// SPDX-License-Identifier: MIT
// 1.13.0 (Frame Warp, step 0): NVIDIA's Reflex 2 Frame Warp runtime (nvngx_latewarp.dll, NGX feature 15) on a
// made-up frame, outside any game: whether the runtime runs when MFG Unlock hosts it itself (through
// mfgunlock_nvngx.dll and its own parameter block, as DLSS 5 hosts nvngx_dlssnr.dll), which parameters it reads,
// and whether a known camera turn moves the picture by what the turn predicts.
//
//   latewarp_probe.exe --snippet <nvngx_latewarp.dll> --shim <mfgunlock_nvngx.dll> [--degrees F] [--size WxH]
//                      [--matrix-buffer [--buffer-only]]
//
// --matrix-buffer also hands the runtime Latewarp.MatrixBuffer, which the card reads when it runs the warp;
// --buffer-only then gives the four matrix pointers no turn at all, so the picture moves only if the buffer wins.
//
// The frame: red counts the column (x / width), green the row, at a constant depth. The camera turns `degrees`
// about its up axis (right is positive); a picture seen from the turned camera moves left by
// (width / 2) * x_scale * tan(degrees) pixels at the centre. Exit codes: 0 the shift matches within a pixel,
// 3 the runtime ran but the shift is wrong, 1 failed.
//
// The parameter names follow chasmlol's reflex2-framewarp-reshade (MIT), src/latewarp.cpp.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <DirectXPackedVector.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

#include "../src/addons/mfgunlock/nr_parameters.hpp"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX::PackedVector;

namespace {
constexpr int kFeatureLatewarp = 15;
constexpr int kSnippetSdk = 0x15;

[[noreturn]] void Fail(const char* what, unsigned code = 0) {
  std::printf("latewarp_probe: FAIL %s (0x%08x)\n", what, code);
  std::exit(1);
}
void Check(HRESULT hr, const char* what) {
  if (FAILED(hr)) Fail(what, static_cast<unsigned>(hr));
}

struct Gpu {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  UINT64 value = 0;
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  void Submit() {
    Check(list->Close(), "close list");
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    Check(queue->Signal(fence.Get(), ++value), "signal");
    if (fence->GetCompletedValue() < value) {
      fence->SetEventOnCompletion(value, event);
      if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0) Fail("GPU wait timed out");
    }
    Check(device->GetDeviceRemovedReason(), "device removed");
    Check(allocator->Reset(), "allocator reset");
    Check(list->Reset(allocator.Get(), nullptr), "list reset");
  }
  void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition.pResource = r;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &b);
  }
};

ComPtr<ID3D12Resource> Texture(ID3D12Device* device, UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                               D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = format;
  d.SampleDesc.Count = 1;
  d.Flags = flags;
  ComPtr<ID3D12Resource> r;
  Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "texture");
  return r;
}
ComPtr<ID3D12Resource> Buffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES heap{type};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = bytes;
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> r;
  Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "buffer");
  return r;
}

// Row-vector, row-major matrices (clip = world * WorldToView * ViewToClip), as the runtime takes them.
using Mat = float[16];
void Multiply(const float* a, const float* b, float* out) {
  float r[16];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += double(a[i * 4 + k]) * b[k * 4 + j];
      r[i * 4 + j] = float(s);
    }
  std::memcpy(out, r, sizeof(r));
}
bool Invert(const float* m, float* out) {
  double a[4][8];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
  for (int c = 0; c < 4; ++c) {
    int p = c;
    for (int r = c + 1; r < 4; ++r)
      if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
    if (std::fabs(a[p][c]) < 1e-12) return false;
    if (p != c)
      for (int j = 0; j < 8; ++j) std::swap(a[p][j], a[c][j]);
    const double d = a[c][c];
    for (int j = 0; j < 8; ++j) a[c][j] /= d;
    for (int r = 0; r < 4; ++r)
      if (r != c) {
        const double f = a[r][c];
        for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
      }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[i * 4 + j] = float(a[i][j + 4]);
  return true;
}
// A camera at the origin turned `yaw` radians about the world's up (Y): its right, up and forward as columns.
void WorldToView(double yaw, float* out) {
  const double c = std::cos(yaw), s = std::sin(yaw);
  const double right[3] = {c, 0, -s}, up[3] = {0, 1, 0}, fwd[3] = {s, 0, c};
  const float m[16] = {float(right[0]), float(up[0]), float(fwd[0]), 0, float(right[1]), float(up[1]), float(fwd[1]), 0,
                       float(right[2]), float(up[2]), float(fwd[2]), 0, 0, 0, 0, 1};
  std::memcpy(out, m, sizeof(m));
}
// Left-handed perspective, depth 0 at `near_z` and 1 at `far_z`.
void Projection(double fov_y, double aspect, double near_z, double far_z, float* out) {
  const double ys = 1.0 / std::tan(fov_y / 2), xs = ys / aspect, q = far_z / (far_z - near_z);
  const float m[16] = {float(xs), 0, 0, 0, 0, float(ys), 0, 0, 0, 0, float(q), 1, 0, 0, float(-near_z * q), 0};
  std::memcpy(out, m, sizeof(m));
}
void SetSubrect(NVSDK_NGX_Parameter* p, const char* key, UINT w, UINT h) {
  char name[128];
  std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
  p->Set(name, 0u);
  std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
  p->Set(name, 0u);
  std::snprintf(name, sizeof(name), "%s.Subrect.Width", key);
  p->Set(name, w);
  std::snprintf(name, sizeof(name), "%s.Subrect.Height", key);
  p->Set(name, h);
}
void PrintAsked(const mfgunlock::nr::Parameters& p, const char* when) {
  std::printf("parameters the runtime read %s:\n", when);
  for (const auto& [name, found] : p.Asked()) std::printf("  %-48s %s\n", name.c_str(), found ? "given" : "missing");
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::wstring snippet_path, shim_path;
  double degrees = 2.0;
  UINT w = 1280, h = 720, dw = 0, dh = 0;
  bool rgba8 = false;
  std::wstring core_path, core_folder, aftermath_path;
  std::string agility;  // a game's Agility SDK folder (its D3D12Core.dll)
  UINT agility_version = 615;
  UINT big_heap = 0, big_samplers = 0;  // shader-visible descriptors a game holds before the runtime starts
  unsigned aftermath_flags = 0x1 | 0x2 | 0x8;
  bool matrix_buffer = false, buffer_only = false, same_list = false;
  // --hud: a magenta HUD square (top left) in the back buffer, the scene alone as the picture without the HUD, and
  // the square as the HUD layer (alpha 1). --hud-self: the back buffer, HUD included, as the picture without the HUD
  // too (a generated frame's case). --hud-premul: Latewarp.UsePremultiplyUIAlpha 1.
  int hud_mode = 0;
  // --nowarp FORMAT: Latewarp.NoWarpMask, a square (bottom right) at 1 in a texture of that DXGI format number.
  int nowarp_format = 0;
  bool hud_premul = false, hud_no_backbuffer = false;
  // --history: two frames through one feature. Frame A, drawn `degrees` to the right, is warped to its own camera;
  // frame B, drawn straight ahead, is warped `degrees` to the right. Red is the world's direction (azimuth), so the
  // strip at B's right edge, which B never saw and A did, comes out right only if the runtime keeps A.
  // --rendered-a / --rendered-b: Latewarp.IsRenderedFrame 1 for that frame; --frame-ids A B; --eval-flags N (B);
  // --mv: a zero R16G16_FLOAT MotionVectors texture.
  bool history = false, rendered_a = false, rendered_b = false, zero_mv = false;
  unsigned id_a = 1, id_b = 2, eval_flags = 0;
  // --guard G (with --history): the picture and the depth G pixels wider on each side, the scene that far past the
  // view, their subrects the middle: whether the runtime reads past a subrect (a guard band we could make).
  UINT guard = 0;
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i];
    const auto next = [&]() -> std::wstring {
      if (i + 1 >= argc) Fail("missing value");
      return argv[++i];
    };
    if (a == L"--snippet") snippet_path = next();
    else if (a == L"--shim") shim_path = next();
    else if (a == L"--degrees") degrees = _wtof(next().c_str());
    else if (a == L"--hud") hud_mode = 1;
    else if (a == L"--nowarp") nowarp_format = _wtoi(next().c_str());
    else if (a == L"--hud-self") hud_mode = 2;
    else if (a == L"--hud-premul") hud_premul = true;
    else if (a == L"--history") history = true;
    else if (a == L"--rendered-a") rendered_a = true;
    else if (a == L"--rendered-b") rendered_b = true;
    else if (a == L"--mv") zero_mv = true;
    else if (a == L"--guard") guard = wcstoul(next().c_str(), nullptr, 10);
    else if (a == L"--eval-flags") eval_flags = wcstoul(next().c_str(), nullptr, 0);
    else if (a == L"--frame-ids") {
      id_a = wcstoul(next().c_str(), nullptr, 10);
      id_b = wcstoul(next().c_str(), nullptr, 10);
    }
    else if (a == L"--hud-no-backbuffer") hud_no_backbuffer = true;
    else if (a == L"--size") {
      const std::wstring s = next();
      if (swscanf_s(s.c_str(), L"%ux%u", &w, &h) != 2) Fail("--size WxH");
    } else if (a == L"--matrix-buffer") matrix_buffer = true;
    else if (a == L"--buffer-only") buffer_only = true;
    // As in a game: the feature created on the list of its first warp, with no submission between the two.
    else if (a == L"--same-list") same_list = true;
    // As in a game: depth at the render resolution, smaller than the picture; an 8-bit back buffer.
    else if (a == L"--depth") {
      const std::wstring s = next();
      if (swscanf_s(s.c_str(), L"%ux%u", &dw, &dh) != 2) Fail("--depth WxH");
    } else if (a == L"--rgba8") rgba8 = true;
    // As in a game: the driver's NGX core (_nvngx.dll) loaded and initialised for the device first, as the
    // game's Streamline does.
    else if (a == L"--core") core_path = next();
    // With --core: the runtime loaded by the driver's NGX from this folder (Frame Warp's second route).
    else if (a == L"--core-route") core_folder = next();
    // As in Cyberpunk 2077: NVIDIA Aftermath on the device (GFSDK_Aftermath_Lib.x64.dll, its flags).
    else if (a == L"--aftermath") aftermath_path = next();
    // As in Cyberpunk 2077: the device made by the game's own D3D12 (Agility SDK) instead of Windows'.
    else if (a == L"--agility") {
      const std::wstring folder = next();
      agility.assign(folder.begin(), folder.end());
    } else if (a == L"--agility-version") agility_version = wcstoul(next().c_str(), nullptr, 10);
    // As in Cyberpunk 2077: a large shader-visible descriptor heap the game made first.
    else if (a == L"--heap") big_heap = wcstoul(next().c_str(), nullptr, 10);
    else if (a == L"--sampler-heap") big_samplers = wcstoul(next().c_str(), nullptr, 10);
    else if (a == L"--aftermath-flags") aftermath_flags = wcstoul(next().c_str(), nullptr, 16);
    else Fail("unknown argument");
  }
  if (snippet_path.empty() || shim_path.empty()) Fail("--snippet and --shim are required");

  Gpu gpu;
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "factory");
  Check(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)), "adapter");
  DXGI_ADAPTER_DESC1 adesc{};
  adapter->GetDesc1(&adesc);
  std::printf("adapter: %ls\n", adesc.Description);
  if (!agility.empty()) {
    ComPtr<ID3D12SDKConfiguration1> config;
    Check(D3D12GetInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&config)), "SDK configuration");
    ComPtr<ID3D12DeviceFactory> factory;
    Check(config->CreateDeviceFactory(agility_version, agility.c_str(), IID_PPV_ARGS(&factory)), "Agility SDK device factory");
    Check(factory->CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&gpu.device)), "device (Agility SDK)");
    std::printf("device from the Agility SDK %u at %s\n", agility_version, agility.c_str());
  } else
    Check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&gpu.device)), "device");
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  Check(gpu.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue)), "queue");
  Check(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator)), "allocator");
  Check(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr,
                                      IID_PPV_ARGS(&gpu.list)),
        "list");
  Check(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)), "fence");
  std::vector<ComPtr<ID3D12DescriptorHeap>> game_heaps;
  for (const auto& [count, type] : {std::pair{big_heap, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV},
                                    std::pair{big_samplers, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER}}) {
    if (count == 0) continue;
    D3D12_DESCRIPTOR_HEAP_DESC hd{type, count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> heap;
    const HRESULT hr = gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    std::printf("the game's shader-visible heap: %u descriptors of type %d: 0x%08lx\n", count, int(type), hr);
    if (SUCCEEDED(hr)) game_heaps.push_back(heap);
  }

  if (!aftermath_path.empty()) {
    const HMODULE am = LoadLibraryW(aftermath_path.c_str());
    if (!am) Fail("aftermath did not load", GetLastError());
    using AmInit = unsigned(__cdecl*)(unsigned, unsigned, ID3D12Device*);
    const auto init = reinterpret_cast<AmInit>(GetProcAddress(am, "GFSDK_Aftermath_DX12_Initialize"));
    if (!init) Fail("no GFSDK_Aftermath_DX12_Initialize");
    unsigned result = 0, version = 0;
    for (version = 0x200; version < 0x240; ++version)
      if ((result = init(version, aftermath_flags, gpu.device.Get())) == 0x1) break;
    std::printf("Aftermath DX12 Initialize (version 0x%x, flags 0x%x): 0x%08x\n", version, aftermath_flags, result);
  }
  NVSDK_NGX_Parameter* core_params = nullptr;
  void *core_create = nullptr, *core_evaluate = nullptr, *core_release = nullptr;
  if (!core_path.empty()) {
    const HMODULE core = LoadLibraryW(core_path.c_str());
    if (!core) Fail("core did not load", GetLastError());
    using CoreInit = int(__cdecl*)(unsigned long long, const wchar_t*, ID3D12Device*, const void*, int);
    const auto core_init = reinterpret_cast<CoreInit>(GetProcAddress(core, "NVSDK_NGX_D3D12_Init"));
    if (!core_init) Fail("core has no NVSDK_NGX_D3D12_Init");
    wchar_t t[MAX_PATH]{};
    GetTempPathW(MAX_PATH, t);
    const wchar_t* paths[] = {core_folder.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = 1;
    const int c = core_init(231313132ull, t, gpu.device.Get(), core_folder.empty() ? nullptr : &common, 0x15);
    std::printf("core NVSDK_NGX_D3D12_Init: 0x%08x\n", unsigned(c));
    if (!core_folder.empty()) {
      if (c != 1) Fail("core Init", unsigned(c));
      using Alloc = int(__cdecl*)(NVSDK_NGX_Parameter**);
      Check(HRESULT(reinterpret_cast<Alloc>(GetProcAddress(core, "NVSDK_NGX_D3D12_AllocateParameters"))(&core_params) == 1 ? 0 : -1),
            "core parameters");
      core_create = GetProcAddress(core, "NVSDK_NGX_D3D12_CreateFeature");
      core_evaluate = GetProcAddress(core, "NVSDK_NGX_D3D12_EvaluateFeature");
      core_release = GetProcAddress(core, "NVSDK_NGX_D3D12_ReleaseFeature");
    }
  }
  // 1. The runtime, through the shim.
  const HMODULE shim = LoadLibraryW(shim_path.c_str());
  const HMODULE snippet = LoadLibraryExW(snippet_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!shim) Fail("shim did not load", GetLastError());
  if (!snippet) Fail("snippet did not load", GetLastError());
  using ShimInit = int(__cdecl*)(void*, unsigned long long, const wchar_t*, void*, int, const void*);
  using ShimCreate = int(__cdecl*)(void*, void*, int, void*, void**);
  using ShimEvaluate = int(__cdecl*)(void*, void*, const void*, const void*, void*);
  using ShimRelease = int(__cdecl*)(void*, void*);
  const auto shim_init = reinterpret_cast<ShimInit>(GetProcAddress(shim, "MfgNr_Init"));
  const auto shim_create = reinterpret_cast<ShimCreate>(GetProcAddress(shim, "MfgNr_Create"));
  const auto shim_evaluate = reinterpret_cast<ShimEvaluate>(GetProcAddress(shim, "MfgNr_Evaluate"));
  const auto shim_release = reinterpret_cast<ShimRelease>(GetProcAddress(shim, "MfgNr_Release"));
  void* lw_init = GetProcAddress(snippet, "NVSDK_NGX_D3D12_Init_Ext");
  void* lw_create = GetProcAddress(snippet, "NVSDK_NGX_D3D12_CreateFeature");
  void* lw_evaluate = GetProcAddress(snippet, "NVSDK_NGX_D3D12_EvaluateFeature");
  void* lw_release = GetProcAddress(snippet, "NVSDK_NGX_D3D12_ReleaseFeature");
  if (!shim_init || !shim_create || !shim_evaluate || !shim_release || !lw_init || !lw_create || !lw_evaluate ||
      !lw_release)
    Fail("missing exports");
  wchar_t temp[MAX_PATH]{};
  GetTempPathW(MAX_PATH, temp);
  int r = shim_init(lw_init, 0x1000000ull, temp, gpu.device.Get(), kSnippetSdk, nullptr);
  std::printf("snippet Init_Ext: 0x%08x\n", unsigned(r));
  if (r != 1) Fail("snippet Init_Ext", unsigned(r));

  auto* params = new mfgunlock::nr::Parameters();
  NVSDK_NGX_Parameter* p = core_params ? core_params : static_cast<NVSDK_NGX_Parameter*>(params);
  p->Set("Latewarp.Output.Width", w);
  p->Set("Latewarp.Output.Height", h);
  p->Set("CreationNodeMask", 1u);
  p->Set("VisibilityNodeMask", 1u);
  NVSDK_NGX_Handle* feature = nullptr;
  const auto create = [&] {
    r = core_params ? reinterpret_cast<int(__cdecl*)(ID3D12GraphicsCommandList*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**)>(
                          core_create)(gpu.list.Get(), kFeatureLatewarp, core_params, &feature)
                    : shim_create(lw_create, gpu.list.Get(), kFeatureLatewarp, params, reinterpret_cast<void**>(&feature));
    std::printf("CreateFeature(15): 0x%08x\n", unsigned(r));
    PrintAsked(*params, "at creation");
    if (r != 1 || feature == nullptr) Fail("CreateFeature", unsigned(r));
  };
  if (!same_list) {
    create();
    gpu.Submit();
  }

  // 2. The frame: red the column, green the row; depth 0.5 everywhere (about 0.2 m away; the turn alone moves it).
  if (dw == 0 || dh == 0) {
    dw = w;
    dh = h;
  }
  const DXGI_FORMAT picture = rgba8 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
  auto color = Texture(gpu.device.Get(), w, h, picture, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_COPY_DEST);
  auto depth = Texture(gpu.device.Get(), dw, dh, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_COPY_DEST);
  auto output = Texture(gpu.device.Get(), w, h, picture,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT cfp{}, dfp{};
  UINT64 cbytes = 0, dbytes = 0;
  const D3D12_RESOURCE_DESC cdesc = color->GetDesc(), ddesc = depth->GetDesc();
  gpu.device->GetCopyableFootprints(&cdesc, 0, 1, 0, &cfp, nullptr, nullptr, &cbytes);
  gpu.device->GetCopyableFootprints(&ddesc, 0, 1, 0, &dfp, nullptr, nullptr, &dbytes);
  auto cup = Buffer(gpu.device.Get(), cbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto dup = Buffer(gpu.device.Get(), dbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = Buffer(gpu.device.Get(), cbytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
  {
    uint8_t* m = nullptr;
    Check(cup->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map colour");
    for (UINT y = 0; y < h; ++y) {
      if (rgba8) {
        auto* row8 = m + cfp.Offset + size_t(y) * cfp.Footprint.RowPitch;
        for (UINT x = 0; x < w; ++x) {
          row8[x * 4 + 0] = uint8_t((x + 0.5f) / w * 255.f + 0.5f);
          row8[x * 4 + 1] = uint8_t((y + 0.5f) / h * 255.f + 0.5f);
          row8[x * 4 + 2] = 64;
          row8[x * 4 + 3] = 255;
        }
        continue;
      }
      auto* row = reinterpret_cast<HALF*>(m + cfp.Offset + size_t(y) * cfp.Footprint.RowPitch);
      for (UINT x = 0; x < w; ++x) {
        row[x * 4 + 0] = XMConvertFloatToHalf((x + 0.5f) / w);
        row[x * 4 + 1] = XMConvertFloatToHalf((y + 0.5f) / h);
        row[x * 4 + 2] = XMConvertFloatToHalf(0.25f);
        row[x * 4 + 3] = XMConvertFloatToHalf(1.f);
      }
    }
    cup->Unmap(0, nullptr);
    Check(dup->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map depth");
    for (UINT y = 0; y < dh; ++y) {
      auto* row = reinterpret_cast<float*>(m + dfp.Offset + size_t(y) * dfp.Footprint.RowPitch);
      for (UINT x = 0; x < dw; ++x) row[x] = 0.5f;
    }
    dup->Unmap(0, nullptr);
  }
  D3D12_TEXTURE_COPY_LOCATION ct{color.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION cb{cup.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  cb.PlacedFootprint = cfp;
  gpu.list->CopyTextureRegion(&ct, 0, 0, 0, &cb, nullptr);
  D3D12_TEXTURE_COPY_LOCATION dt{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION db{dup.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  db.PlacedFootprint = dfp;
  gpu.list->CopyTextureRegion(&dt, 0, 0, 0, &db, nullptr);
  gpu.Barrier(color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  gpu.Barrier(depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  gpu.Submit();
  // The HUD square, its back buffer (scene + square) and its layer (square, alpha 1; transparent elsewhere).
  const UINT hx0 = w / 8, hy0 = h / 8, hsize = 64;
  const auto in_hud = [&](UINT x, UINT y) { return x >= hx0 && x < hx0 + hsize && y >= hy0 && y < hy0 + hsize; };
  ComPtr<ID3D12Resource> hud_bb, hud_ui, hud_up_bb, hud_up_ui;
  if (hud_mode != 0) {
    hud_bb = Texture(gpu.device.Get(), w, h, picture, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    hud_ui = Texture(gpu.device.Get(), w, h, picture, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    hud_up_bb = Buffer(gpu.device.Get(), cbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    hud_up_ui = Buffer(gpu.device.Get(), cbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    const auto put = [&](uint8_t* m, UINT x, UINT y, float r, float g, float b, float a) {
      if (rgba8) {
        auto* p8 = m + cfp.Offset + size_t(y) * cfp.Footprint.RowPitch + x * 4;
        p8[0] = uint8_t(r * 255.f + 0.5f);
        p8[1] = uint8_t(g * 255.f + 0.5f);
        p8[2] = uint8_t(b * 255.f + 0.5f);
        p8[3] = uint8_t(a * 255.f + 0.5f);
        return;
      }
      auto* p16 = reinterpret_cast<HALF*>(m + cfp.Offset + size_t(y) * cfp.Footprint.RowPitch) + x * 4;
      p16[0] = XMConvertFloatToHalf(r);
      p16[1] = XMConvertFloatToHalf(g);
      p16[2] = XMConvertFloatToHalf(b);
      p16[3] = XMConvertFloatToHalf(a);
    };
    uint8_t *mb = nullptr, *mu = nullptr;
    Check(hud_up_bb->Map(0, nullptr, reinterpret_cast<void**>(&mb)), "map hud");
    Check(hud_up_ui->Map(0, nullptr, reinterpret_cast<void**>(&mu)), "map hud");
    for (UINT y = 0; y < h; ++y)
      for (UINT x = 0; x < w; ++x) {
        const bool hud = in_hud(x, y);
        if (hud) put(mb, x, y, 1, 0, 1, 1);
        else put(mb, x, y, (x + 0.5f) / w, (y + 0.5f) / h, rgba8 ? 64 / 255.f : 0.25f, 1);
        put(mu, x, y, hud ? 1.f : 0.f, 0, hud ? 1.f : 0.f, hud ? 1.f : 0.f);
      }
    hud_up_bb->Unmap(0, nullptr);
    hud_up_ui->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION t1{hud_bb.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION s1{hud_up_bb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    s1.PlacedFootprint = cfp;
    gpu.list->CopyTextureRegion(&t1, 0, 0, 0, &s1, nullptr);
    D3D12_TEXTURE_COPY_LOCATION t2{hud_ui.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION s2{hud_up_ui.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    s2.PlacedFootprint = cfp;
    gpu.list->CopyTextureRegion(&t2, 0, 0, 0, &s2, nullptr);
    gpu.Barrier(hud_bb.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    gpu.Barrier(hud_ui.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    gpu.Submit();
  }

  // The no-warp square: x 5w/8..5w/8+96, y 5h/8..5h/8+96, value 1 (every channel), 0 elsewhere.
  const UINT nx0 = 5 * w / 8, ny0 = 5 * h / 8, nsize = 96;
  ComPtr<ID3D12Resource> nowarp, nowarp_up;
  if (nowarp_format != 0) {
    const auto format = static_cast<DXGI_FORMAT>(nowarp_format);
    nowarp = Texture(gpu.device.Get(), w, h, format, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT nfp{};
    UINT64 nbytes = 0;
    const D3D12_RESOURCE_DESC nd = nowarp->GetDesc();
    UINT rows = 0;
    UINT64 row_bytes = 0;
    gpu.device->GetCopyableFootprints(&nd, 0, 1, 0, &nfp, &rows, &row_bytes, &nbytes);
    const UINT pixel = static_cast<UINT>(row_bytes / w);
    nowarp_up = Buffer(gpu.device.Get(), nbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* m = nullptr;
    Check(nowarp_up->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map no-warp");
    std::memset(m, 0, static_cast<size_t>(nbytes));
    for (UINT y = ny0; y < ny0 + nsize; ++y)
      for (UINT x = nx0; x < nx0 + nsize; ++x) {
        uint8_t* p = m + nfp.Offset + size_t(y) * nfp.Footprint.RowPitch + size_t(x) * pixel;
        if (pixel == 4 && format == DXGI_FORMAT_R32_FLOAT) {
          const float one = 1.f;
          std::memcpy(p, &one, 4);
        } else if (pixel == 2 && format == DXGI_FORMAT_R16_FLOAT) {
          const HALF one = XMConvertFloatToHalf(1.f);
          std::memcpy(p, &one, 2);
        } else {
          std::memset(p, 0xFF, pixel);
        }
      }
    nowarp_up->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION t{nowarp.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION s{nowarp_up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    s.PlacedFootprint = nfp;
    gpu.list->CopyTextureRegion(&t, 0, 0, 0, &s, nullptr);
    gpu.Barrier(nowarp.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    gpu.Submit();
  }

  // 3. The cameras: drawn straight ahead, aimed `degrees` to the right.
  const double kPi = 3.14159265358979323846, yaw = degrees * kPi / 180.0, fov = 60.0 * kPi / 180.0;
  float drawn_view[16], aimed_view[16], proj[16];
  WorldToView(0.0, drawn_view);
  WorldToView(yaw, aimed_view);
  Projection(fov, double(w) / h, 0.1, 1000.0, proj);
  // Latewarp.MatrixBuffer: [0..15] target clip -> rendered clip, [16..31] its inverse.
  ComPtr<ID3D12Resource> mbuf;
  if (matrix_buffer) {
    float vp_t[16], vp_r[16], inv_t[16], m[32];
    Multiply(aimed_view, proj, vp_t);
    Multiply(drawn_view, proj, vp_r);
    if (!Invert(vp_t, inv_t)) Fail("matrix inverse");
    Multiply(inv_t, vp_r, m);
    if (!Invert(m, m + 16)) Fail("matrix inverse");
    mbuf = Buffer(gpu.device.Get(), 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped = nullptr;
    Check(mbuf->Map(0, nullptr, &mapped), "map matrix buffer");
    std::memcpy(mapped, m, sizeof(m));
    mbuf->Unmap(0, nullptr);
  }

  if (history) {
    // The world's direction at each pixel for a camera turned `cam` radians: red (azimuth + 90 degrees) / 180.
    // With a guard band, the picture and the depth are `guard` wider on each side and the subrects their middle.
    const UINT gw = w + 2 * guard, gh = h + 2 * guard;
    ComPtr<ID3D12Resource> wide = color, wide_depth = depth, wide_up = cup;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT wfp = cfp;
    if (guard != 0) {
      wide = Texture(gpu.device.Get(), gw, gh, picture, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      wide_depth = Texture(gpu.device.Get(), gw, gh, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
      const D3D12_RESOURCE_DESC wd = wide->GetDesc(), wdd = wide_depth->GetDesc();
      UINT64 wbytes = 0, wdbytes = 0;
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT wdfp{};
      gpu.device->GetCopyableFootprints(&wd, 0, 1, 0, &wfp, nullptr, nullptr, &wbytes);
      gpu.device->GetCopyableFootprints(&wdd, 0, 1, 0, &wdfp, nullptr, nullptr, &wdbytes);
      wide_up = Buffer(gpu.device.Get(), wbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
      auto wdup = Buffer(gpu.device.Get(), wdbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
      uint8_t* m = nullptr;
      Check(wdup->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map wide depth");
      for (UINT y = 0; y < gh; ++y) {
        auto* row = reinterpret_cast<float*>(m + wdfp.Offset + size_t(y) * wdfp.Footprint.RowPitch);
        for (UINT x = 0; x < gw; ++x) row[x] = 0.5f;
      }
      wdup->Unmap(0, nullptr);
      D3D12_TEXTURE_COPY_LOCATION t{wide_depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION f{wdup.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      f.PlacedFootprint = wdfp;
      gpu.list->CopyTextureRegion(&t, 0, 0, 0, &f, nullptr);
      gpu.Barrier(wide_depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      gpu.Submit();
    }
    const auto upload_view = [&](double cam) {
      uint8_t* m = nullptr;
      Check(wide_up->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map colour");
      for (UINT y = 0; y < gh; ++y) {
        auto* row = reinterpret_cast<HALF*>(m + wfp.Offset + size_t(y) * wfp.Footprint.RowPitch);
        for (UINT x = 0; x < gw; ++x) {
          const double ndc = 2.0 * (double(x) - guard + 0.5) / w - 1.0, az = cam + std::atan(ndc / proj[0]);
          row[x * 4 + 0] = XMConvertFloatToHalf(float((az * 180.0 / kPi + 90.0) / 180.0));
          row[x * 4 + 1] = XMConvertFloatToHalf((double(y) - guard + 0.5f) / h);
          row[x * 4 + 2] = XMConvertFloatToHalf(0.25f);
          row[x * 4 + 3] = XMConvertFloatToHalf(1.f);
        }
      }
      wide_up->Unmap(0, nullptr);
      gpu.Barrier(wide.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      D3D12_TEXTURE_COPY_LOCATION t{wide.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION f{wide_up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      f.PlacedFootprint = wfp;
      gpu.list->CopyTextureRegion(&t, 0, 0, 0, &f, nullptr);
      gpu.Barrier(wide.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      gpu.Submit();
    };
    ComPtr<ID3D12Resource> mv;
    if (zero_mv) {
      mv = Texture(gpu.device.Get(), dw, dh, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    ComPtr<ID3D12Resource> mbufs[2];
    const auto evaluate = [&](int n, double drawn_yaw, double aimed_yaw, bool rendered, unsigned id, unsigned flags) {
      float dv[16], av[16], vp_t[16], vp_r[16], inv_t[16], mm[32];
      WorldToView(drawn_yaw, dv);
      WorldToView(aimed_yaw, av);
      Multiply(av, proj, vp_t);
      Multiply(dv, proj, vp_r);
      if (!Invert(vp_t, inv_t)) Fail("matrix inverse");
      Multiply(inv_t, vp_r, mm);
      if (!Invert(mm, mm + 16)) Fail("matrix inverse");
      mbufs[n] = Buffer(gpu.device.Get(), 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
      void* mapped = nullptr;
      Check(mbufs[n]->Map(0, nullptr, &mapped), "map matrix buffer");
      std::memcpy(mapped, mm, sizeof(mm));
      mbufs[n]->Unmap(0, nullptr);
      static float keep[4][16];
      std::memcpy(keep[0], av, 64);
      std::memcpy(keep[1], proj, 64);
      std::memcpy(keep[2], dv, 64);
      std::memcpy(keep[3], proj, 64);
      p->Set("Latewarp.HudlessColor", wide.Get());
      p->Set("Latewarp.Backbuffer", static_cast<ID3D12Resource*>(nullptr));
      p->Set("Latewarp.UIColorAlpha", static_cast<ID3D12Resource*>(nullptr));
      p->Set("Depth", wide_depth.Get());
      p->Set("MotionVectors", mv.Get());
      p->Set("Latewarp.NoWarpMask", static_cast<ID3D12Resource*>(nullptr));
      p->Set("Output", output.Get());
      SetSubrect(p, "Latewarp.Output", w, h);
      SetSubrect(p, "Latewarp.MV", dw, dh);
      for (const char* key : {"Latewarp.HudlessColor", "Latewarp.Depth"}) {
        SetSubrect(p, key, guard != 0 ? w : (std::strcmp(key, "Latewarp.Depth") == 0 ? dw : w),
                   guard != 0 ? h : (std::strcmp(key, "Latewarp.Depth") == 0 ? dh : h));
        char name[96];
        std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
        p->Set(name, guard);
        std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
        p->Set(name, guard);
      }
      p->Set("Latewarp.MatrixBuffer", static_cast<void*>(mbufs[n].Get()));
      p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(keep[0]));
      p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(keep[1]));
      p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(keep[2]));
      p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(keep[3]));
      p->Set("Latewarp.DepthInverted", 0u);
      p->Set("Latewarp.EvalFlags", flags);
      p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
      p->Set("Latewarp.IsRenderedFrame", rendered ? 1u : 0u);
      p->Set("Latewarp.FrameID", id);
      p->Set("Jitter.Offset.X", 0.0f);
      p->Set("Jitter.Offset.Y", 0.0f);
      r = shim_evaluate(lw_evaluate, gpu.list.Get(), feature, params, nullptr);
      std::printf("frame %c EvaluateFeature: 0x%08x\n", n == 0 ? 'A' : 'B', unsigned(r));
      if (r != 1) Fail("EvaluateFeature", unsigned(r));
    };
    // Frame A: drawn and shown `degrees` to the right.
    upload_view(yaw);
    evaluate(0, yaw, yaw, rendered_a, id_a, 0);
    gpu.Submit();
    // Frame B: drawn straight ahead, shown `degrees` to the right.
    upload_view(0.0);
    evaluate(1, 0.0, yaw, rendered_b, id_b, eval_flags);
    gpu.Barrier(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION ot{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION rb{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    rb.PlacedFootprint = cfp;
    gpu.list->CopyTextureRegion(&rb, 0, 0, 0, &ot, nullptr);
    gpu.Submit();
    PrintAsked(*params, "over both frames");
    uint8_t* m = nullptr;
    D3D12_RANGE all{0, static_cast<SIZE_T>(cbytes)};
    Check(readback->Map(0, &all, reinterpret_cast<void**>(&m)), "map readback");
    const auto red = [&](UINT x, UINT y) {
      return XMConvertHalfToFloat(reinterpret_cast<const HALF*>(m + cfp.Offset + size_t(y) * cfp.Footprint.RowPitch)[x * 4]);
    };
    // B saw azimuths up to atan(1 / x_scale); beyond that, at the right of the output, only A did.
    const double edge = std::atan(1.0 / proj[0]);
    double seen_err = 0, strip_err = 0;
    int seen_n = 0, strip_n = 0, strip_good = 0;
    for (UINT y = h / 4; y < 3 * h / 4; y += 8)
      for (UINT x = 0; x < w; ++x) {
        const double ndc = 2.0 * (x + 0.5) / w - 1.0, az = yaw + std::atan(ndc / proj[0]);
        const double got = red(x, y) * 180.0 - 90.0, want = az * 180.0 / kPi, err = std::fabs(got - want);
        if (az > edge + 0.2 * kPi / 180) {
          strip_err += err;
          strip_n += 1;
          strip_good += err < 0.5 ? 1 : 0;
        } else if (az < edge - 0.2 * kPi / 180) {
          seen_err += err;
          seen_n += 1;
        }
      }
    readback->Unmap(0, nullptr);
    std::printf("seen by B: mean error %.3f deg over %d pixels\n", seen_n ? seen_err / seen_n : 0.0, seen_n);
    std::printf("only A saw (right strip): mean error %.3f deg over %d pixels, %d within 0.5 deg (%.1f%%)\n",
                strip_n ? strip_err / strip_n : 0.0, strip_n, strip_good, strip_n ? 100.0 * strip_good / strip_n : 0.0);
    shim_release(lw_release, feature);
    return 0;
  }
  // 4. The warp.
  p->Set("Latewarp.HudlessColor", hud_mode == 2 ? hud_bb.Get() : color.Get());
  p->Set("Latewarp.Backbuffer", hud_mode != 0 && !hud_no_backbuffer ? hud_bb.Get() : static_cast<ID3D12Resource*>(nullptr));
  p->Set("Latewarp.UIColorAlpha", hud_mode != 0 ? hud_ui.Get() : static_cast<ID3D12Resource*>(nullptr));
  p->Set("Depth", depth.Get());
  p->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
  p->Set("Latewarp.NoWarpMask", nowarp.Get());
  p->Set("Output", output.Get());
  for (const char* key : {"Latewarp.HudlessColor", "Latewarp.Depth", "Latewarp.Output", "Latewarp.Backbuffer",
                          "Latewarp.UIColorAlpha"})
    SetSubrect(p, key, std::strcmp(key, "Latewarp.Depth") == 0 ? dw : w, std::strcmp(key, "Latewarp.Depth") == 0 ? dh : h);
  SetSubrect(p, "Latewarp.NoWarpMask", nowarp ? w : 0, nowarp ? h : 0);
  p->Set("Latewarp.MatrixBuffer", static_cast<void*>(mbuf.Get()));
  p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(matrix_buffer && buffer_only ? drawn_view : aimed_view));
  p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(proj));
  p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(drawn_view));
  p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(proj));
  p->Set("Latewarp.DepthInverted", 0u);
  p->Set("Latewarp.EvalFlags", 0u);
  p->Set("Latewarp.UsePremultiplyUIAlpha", hud_premul ? 1u : 0u);
  p->Set("Latewarp.IsRenderedFrame", 0u);
  p->Set("Latewarp.FrameID", 1u);
  if (same_list) create();
  r = core_params ? reinterpret_cast<int(__cdecl*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*,
                                                   void*)>(core_evaluate)(gpu.list.Get(), feature, core_params, nullptr)
                  : shim_evaluate(lw_evaluate, gpu.list.Get(), feature, params, nullptr);
  std::printf("EvaluateFeature: 0x%08x\n", unsigned(r));
  PrintAsked(*params, "by the end of the evaluation");
  if (r != 1) Fail("EvaluateFeature", unsigned(r));
  gpu.Barrier(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION ot{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION rb{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  rb.PlacedFootprint = cfp;
  gpu.list->CopyTextureRegion(&rb, 0, 0, 0, &ot, nullptr);
  gpu.Submit();

  // 5. How far the centre moved: the column the red channel says the centre pixel came from.
  uint8_t* m = nullptr;
  D3D12_RANGE all{0, static_cast<SIZE_T>(cbytes)};
  Check(readback->Map(0, &all, reinterpret_cast<void**>(&m)), "map readback");
  const auto at = [&](UINT x, UINT y, int c) {
    if (rgba8) return (m + cfp.Offset + size_t(y) * cfp.Footprint.RowPitch)[x * 4 + c] / 255.f;
    return XMConvertHalfToFloat(
        reinterpret_cast<const HALF*>(m + cfp.Offset + size_t(y) * cfp.Footprint.RowPitch)[x * 4 + c]);
  };
  const UINT cx = w / 2, cy = h / 2;
  const double from_column = at(cx, cy, 0) * w - 0.5, from_row = at(cx, cy, 1) * h - 0.5;
  const double moved = cx - from_column;  // content moved left: the centre now shows a column to its right
  const double expected = -(w / 2.0) * proj[0] * std::tan(yaw);
  std::printf("centre (%u, %u) shows column %.2f, row %.2f: moved %.2f px; the turn predicts %.2f px\n", cx, cy,
              from_column, from_row, moved, expected);
  int left_black = 0;
  for (UINT x = 0; x < w; ++x) left_black += at(x, cy, 0) == 0.f && at(x, cy, 1) == 0.f ? 1 : 0;
  std::printf("black pixels on the centre row: %d\n", left_black);
  if (nowarp) {
    // The no-warp square's centre and a row through it: the column each pixel shows (unmoved: its own).
    const UINT sy = ny0 + nsize / 2;
    std::printf("no-warp square x %u..%u, row %u:", nx0, nx0 + nsize - 1, sy);
    for (UINT x = nx0 - 48; x < nx0 + nsize + 48; x += 12) std::printf(" %u:%+.1f", x, at(x, sy, 0) * w - 0.5 - x);
    std::printf("\n(each: column shown minus own column; 0 = not warped, about +22 = warped)\n");
  }
  if (hud_mode != 0) {
    // Where the square was: still magenta if the HUD stayed. Each of its rows: magenta pixels, and the first one.
    const UINT sy = hy0 + hsize / 2;
    int magenta = 0, first = -1, last = -1;
    for (UINT x = 0; x < w / 2; ++x) {
      const bool is = at(x, sy, 0) > 0.9f && at(x, sy, 1) < 0.1f && at(x, sy, 2) > 0.9f;
      if (is) {
        magenta += 1;
        if (first < 0) first = int(x);
        last = int(x);
      }
    }
    std::printf("HUD row %u: %d magenta pixels from x %d to %d (the square is x %u..%u); centre of the square "
                "(%.2f, %.2f, %.2f)\n",
                sy, magenta, first, last, hx0, hx0 + hsize - 1, at(hx0 + hsize / 2, sy, 0), at(hx0 + hsize / 2, sy, 1),
                at(hx0 + hsize / 2, sy, 2));
  }
  readback->Unmap(0, nullptr);
  if (core_params) reinterpret_cast<int(__cdecl*)(NVSDK_NGX_Handle*)>(core_release)(feature);
  else shim_release(lw_release, feature);
  if (std::fabs(moved - expected) <= 1.0 && std::fabs(from_row - cy) <= 1.0) {
    std::printf("latewarp_probe: OK\n");
    return 0;
  }
  std::printf("latewarp_probe: the runtime ran but the picture did not move as the turn predicts\n");
  return 3;
}
