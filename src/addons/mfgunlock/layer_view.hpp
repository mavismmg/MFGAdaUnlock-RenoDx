// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: the depth and the motion vectors frame generation receives, drawn over the game (D3D12), to see whether
// the right ones reach it. The copies are taken on the list that carries frame generation's own call, or, with it
// off, where the game tags them for Streamline (addon_layer_view.inl); the view is drawn just before the present.
//
// How each is shown is dashdogy/MFG-Unlocker's (v1.8.0, source/native/scene_feed/shaders/view.hlsl, MIT):
//   depth   red is near, through yellow, green and blue to violet far away (a log scale), black the far plane;
//   motion  the hue is the direction a point moves (red right, yellow-green up, cyan left, violet down), the
//           brightness how far, black still; needles run from where a point is (the dot) to where it was.
//
// Self-contained: tests/layer_view_tests.cpp draws it on a software device.
#include <d3d12.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>
#include <vector>

namespace mfgunlock::layerview {
using Microsoft::WRL::ComPtr;

enum class Mode : int { kOff = 0, kDepth, kMotion, kBoth };
enum class Encoding : uint32_t { kSdr = 0, kScRgb, kPq };
enum class Source : int { kNone = 0, kFrameGeneration, kTags };
enum class Problem : int { kNone = 0, kFormat, kFailed };

// The panel's choice: this session only, so a game never starts with it.
inline std::atomic<int> g_mode{0};
inline bool Wanted() { return g_mode.load(std::memory_order_relaxed) != 0; }

struct Area {
  uint32_t x = 0, y = 0, width = 0, height = 0;
};
// One frame's inputs. The motion's scale takes a stored value to the screen's 0..1, from this frame to the one before.
struct Frame {
  ComPtr<ID3D12Resource> depth, motion;
  Area depth_area, motion_area;
  float motion_x = 1.f, motion_y = 1.f;
  bool inverted = false;
  Source source = Source::kNone;
  uint64_t tick = 0;
};

// A texture's copy format (one that needs no depth-stencil flag) and how a shader reads it.
struct Formats {
  DXGI_FORMAT copy, view;
};
constexpr Formats FormatsOf(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT:
      return {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT};
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_UNORM:
      return {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM};
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
      return {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS};
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      return {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS};
    case DXGI_FORMAT_R16G16_TYPELESS: return {f, DXGI_FORMAT_R16G16_FLOAT};
    case DXGI_FORMAT_R32G32_TYPELESS: return {f, DXGI_FORMAT_R32G32_FLOAT};
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return {f, DXGI_FORMAT_R16G16B16A16_FLOAT};
    default: return {f, f};
  }
}
// The view's own texture for a back buffer: same copy group, writable by a compute shader. Unknown: not drawn.
constexpr DXGI_FORMAT OutputFormat(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

namespace internal {
inline constexpr D3D12_RESOURCE_STATES kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
inline void Barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  if (from == to) return;
  D3D12_RESOURCE_BARRIER b{};
  b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
  l->ResourceBarrier(1, &b);
}
inline ComPtr<ID3D12Resource> Texture(ID3D12Device* device, uint64_t width, uint32_t height, DXGI_FORMAT format,
                                      D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = width;
  d.Height = height;
  d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = format;
  d.SampleDesc.Count = 1;
  d.Flags = flags;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> texture;
  device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&texture));
  return texture;
}

inline constexpr char kShader[] = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float2> Motion : register(t1);
RWTexture2D<float4> Out : register(u0);
cbuffer Params : register(b0) {
  uint2 size; uint mode; uint flags;      // flags: 1 depth, 2 motion, 4 inverted depth
  float4 depthArea; float4 motionArea;    // texels: x, y, width, height
  float2 motionScale; uint encoding; uint pad;
};
float3 SrgbToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow(abs((c + 0.055) / 1.055), 2.4); }
float3 Pq(float3 light) {
  const float3 p = pow(max(light, 0.0), 0.1593017578125);
  return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
}
// The view's colours are sRGB-encoded; on an HDR chain white is 160 nits.
float3 Encode(float3 c) {
  c = saturate(c);
  if (encoding == 1) return SrgbToLinear(c) * 2.0;
  if (encoding == 2) {
    const float3 lit = SrgbToLinear(c);
    return Pq(float3(dot(lit, float3(0.6274, 0.3293, 0.0433)), dot(lit, float3(0.0691, 0.9195, 0.0114)),
                     dot(lit, float3(0.0164, 0.0880, 0.8956))) * 0.016);
  }
  return c;
}
int3 Texel(float2 uv, float4 area) { return int3(area.xy + clamp(uv * area.zw, 0.0, area.zw - 1.0), 0); }
// From this frame to the one before, in the screen's 0..1. Not a number, or infinite, fails the comparison: zero.
float2 MotionAt(float2 uv) {
  const float2 v = Motion.Load(Texel(uv, motionArea)) * motionScale;
  return abs(v) <= 65504.0 ? v : 0.0;
}
static const float3 kRamp[7] = {
  float3(0.35, 0.10, 0.55), float3(0.15, 0.30, 0.95), float3(0.10, 0.75, 0.90), float3(0.20, 0.80, 0.25),
  float3(0.95, 0.90, 0.15), float3(1.00, 0.55, 0.05), float3(0.95, 0.12, 0.08) };
float3 Ramp(float x) {
  const float f = saturate(x) * 6.0;
  const uint i = min(uint(f), 5u);
  return lerp(kRamp[i], kRamp[i + 1], f - float(i));
}
float3 Stripes(float2 p) { return frac((p.x + p.y) / 24.0) < 0.5 ? 0.10 : 0.20; }
float3 DepthColour(float2 p, float2 uv) {
  if (!(flags & 1)) return Stripes(p);
  const float stored = Depth.Load(Texel(uv, depthArea));
  if (!(abs(stored) <= 3.0e38)) return float3(1, 0, 1);
  const float nearness = (flags & 4) ? stored : 1.0 - stored;
  return nearness <= 0.0 ? 0.0 : Ramp(1.0 + log10(nearness) * 0.25);
}
float3 Hue(float h) { return saturate(abs(frac(h + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0); }
float3 MotionColour(float2 p, float2 uv) {
  if (!(flags & 2)) return Stripes(p);
  const float2 shift = MotionAt(uv) * float2(size);
  const float amount = length(shift);
  float3 colour = 0.0;
  if (amount > 0.0) colour = Hue(frac(atan2(shift.y, -shift.x) / 6.2831853 + 1.0)) * (1.0 - exp(-amount / 8.0));
  const float cell_size = max(16.0, floor(size.y / 36.0)), width = max(1.0, size.y / 1080.0);
  const float2 cell = floor(p / cell_size);
  float ink = 0.0;
  [unroll] for (int row = -1; row <= 1; ++row)
    [unroll] for (int column = -1; column <= 1; ++column) {
      const float2 centre = (cell + float2(column, row) + 0.5) * cell_size;
      if (any(centre < 0.0) || any(centre >= float2(size))) continue;
      float2 tail = MotionAt(centre / float2(size)) * float2(size);
      const float span = length(tail), most = cell_size * 1.5;
      if (span > most) tail *= most / span;
      const float2 along = p - centre;
      const float reach = dot(tail, tail);
      const float t = reach > 0.0001 ? saturate(dot(along, tail) / reach) : 0.0;
      ink = max(ink, 1.0 - smoothstep(0.5 * width, 1.25 * width, length(along - tail * t)));
      ink = max(ink, 1.0 - smoothstep(1.5 * width, 2.5 * width, length(along)));
    }
  return lerp(colour, 1.0, ink);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const float2 p = float2(id.xy) + 0.5, uv = p / float2(size);
  // Both: the same picture, its left half as depth and its right half as motion, a line between.
  const uint middle = size.x / 2;
  float3 colour;
  if (mode == 3 && (id.x == middle || id.x + 1 == middle)) colour = 1.0;
  else if (mode == 1 || (mode == 3 && id.x < middle)) colour = DepthColour(p, uv);
  else colour = MotionColour(p, uv);
  Out[id.xy] = float4(Encode(colour), 1.0);
}
)";
struct Params {
  uint32_t width, height, mode, flags;
  float depth[4], motion[4];
  float scale[2];
  uint32_t encoding, pad;
};
static_assert(sizeof(Params) == 64);
}  // namespace internal

class View {
 public:
  // On frame generation's list: this frame's inputs copied, each left in the state it came in.
  bool Capture(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, D3D12_RESOURCE_STATES depth_state,
               ID3D12Resource* motion, D3D12_RESOURCE_STATES motion_state, Frame inputs) {
    if (list == nullptr || (depth == nullptr && motion == nullptr)) return false;
    std::lock_guard guard(lock_);
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
    if (device != captures_device_) {
      for (Frame& f : ring_) Retire(f);
      latest_ = {};
      captures_device_ = device;
    }
    Frame& f = ring_[ring_next_++ % std::size(ring_)];
    const bool ok = Copy(device.Get(), list, f.depth, depth, depth_state) && Copy(device.Get(), list, f.motion, motion, motion_state);
    if (!ok) return false;
    inputs.depth = depth != nullptr ? f.depth : nullptr;
    inputs.motion = motion != nullptr ? f.motion : nullptr;
    inputs.tick = GetTickCount64();
    latest_ = std::move(inputs);
    return true;
  }
  // The newest inputs, when they are recent.
  bool Latest(Frame& out) {
    std::lock_guard guard(lock_);
    if (latest_.tick == 0 || GetTickCount64() - latest_.tick > 250) return false;
    out = latest_;
    return true;
  }

  // Before the present: the view in place of the back buffer's picture. `frame`'s textures are in `depth_state` and
  // `motion_state`, and left there.
  bool Draw(ID3D12CommandQueue* queue, ID3D12Resource* backbuffer, D3D12_RESOURCE_STATES backbuffer_state, Mode mode,
            Encoding encoding, const Frame& frame, D3D12_RESOURCE_STATES depth_state = internal::kRest,
            D3D12_RESOURCE_STATES motion_state = internal::kRest) {
    using namespace internal;
    if (queue == nullptr || backbuffer == nullptr || mode == Mode::kOff) return false;
    std::lock_guard guard(lock_);
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->GetDeviceRemovedReason())) return false;
    if (device != device_) {
      Reset();
      device_ = device;
    }
    if (problem_ == Problem::kFailed) return false;
    const D3D12_RESOURCE_DESC bb = backbuffer->GetDesc();
    const DXGI_FORMAT format = OutputFormat(bb.Format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
    if (format == DXGI_FORMAT_UNKNOWN || bb.SampleDesc.Count != 1 || bb.DepthOrArraySize != 1 || bb.MipLevels != 1 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0) {
      problem_ = Problem::kFormat;
      return false;
    }
    if (!Prepare()) {
      problem_ = Problem::kFailed;
      return false;
    }
    problem_ = Problem::kNone;
    Slot& slot = slots_[next_++ % kSlots];
    if (fence_->GetCompletedValue() < slot.done) {
      if (FAILED(fence_->SetEventOnCompletion(slot.done, event_)) || WaitForSingleObject(event_, 1000) != WAIT_OBJECT_0)
        return false;  // still in use: this frame goes without the view
    }
    slot.frame = {};
    if (!slot.output || slot.output->GetDesc().Width != bb.Width || slot.output->GetDesc().Height != bb.Height ||
        slot.output->GetDesc().Format != format) {
      slot.output = Texture(device.Get(), bb.Width, bb.Height, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (!slot.output) return false;
    }
    slot.frame = frame;
    if (FAILED(slot.allocator->Reset()) || FAILED(list_->Reset(slot.allocator.Get(), pipeline_.Get()))) return false;

    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const SIZE_T first = static_cast<SIZE_T>(&slot - slots_) * 3 * step;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{heap_->GetCPUDescriptorHandleForHeapStart().ptr + first};
    const auto srv = [&](ID3D12Resource* r, DXGI_FORMAT fallback) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d{};
      d.Format = r != nullptr ? FormatsOf(r->GetDesc().Format).view : fallback;
      d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Texture2D.MipLevels = 1;
      device->CreateShaderResourceView(r, &d, cpu);
      cpu.ptr += step;
    };
    srv(frame.depth.Get(), DXGI_FORMAT_R32_FLOAT);
    srv(frame.motion.Get(), DXGI_FORMAT_R16G16_FLOAT);
    device->CreateUnorderedAccessView(slot.output.Get(), nullptr, nullptr, cpu);

    Params p{};
    p.width = static_cast<uint32_t>(bb.Width);
    p.height = bb.Height;
    p.mode = static_cast<uint32_t>(mode);
    p.flags = (frame.depth ? 1u : 0u) | (frame.motion ? 2u : 0u) | (frame.inverted ? 4u : 0u);
    const auto area = [](float (&to)[4], const Area& a, ID3D12Resource* r) {
      const auto d = r != nullptr ? r->GetDesc() : D3D12_RESOURCE_DESC{};
      const bool whole = a.width == 0 || a.height == 0 || a.x + a.width > d.Width || a.y + a.height > d.Height;
      to[0] = whole ? 0.f : static_cast<float>(a.x);
      to[1] = whole ? 0.f : static_cast<float>(a.y);
      to[2] = whole ? static_cast<float>(d.Width) : static_cast<float>(a.width);
      to[3] = whole ? static_cast<float>(d.Height) : static_cast<float>(a.height);
    };
    area(p.depth, frame.depth_area, frame.depth.Get());
    area(p.motion, frame.motion_area, frame.motion.Get());
    p.scale[0] = frame.motion_x;
    p.scale[1] = frame.motion_y;
    p.encoding = static_cast<uint32_t>(encoding);

    ID3D12GraphicsCommandList* l = list_.Get();
    if (frame.depth) Barrier(l, frame.depth.Get(), depth_state, kRest);
    if (frame.motion) Barrier(l, frame.motion.Get(), motion_state, kRest);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(root_.Get());
    l->SetComputeRoot32BitConstants(0, sizeof(p) / 4, &p, 0);
    l->SetComputeRootDescriptorTable(1, {heap_->GetGPUDescriptorHandleForHeapStart().ptr + first});
    l->Dispatch((p.width + 7) / 8, (p.height + 7) / 8, 1);
    if (frame.depth) Barrier(l, frame.depth.Get(), kRest, depth_state);
    if (frame.motion) Barrier(l, frame.motion.Get(), kRest, motion_state);
    Barrier(l, slot.output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(l, backbuffer, backbuffer_state, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(backbuffer, slot.output.Get());
    Barrier(l, backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, backbuffer_state);
    Barrier(l, slot.output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (FAILED(l->Close())) {
      problem_ = Problem::kFailed;
      return false;
    }
    ID3D12CommandList* lists[] = {l};
    queue->ExecuteCommandLists(1, lists);
    slot.done = ++fence_value_;
    queue->Signal(fence_.Get(), slot.done);
    return true;
  }
  Problem problem() {
    std::lock_guard guard(lock_);
    return problem_;
  }
  // Once per present: replaced copies go two seconds later; with the view off, all of it.
  void Collect(bool on) {
    std::lock_guard guard(lock_);
    const uint64_t now = GetTickCount64();
    if (!on && captures_device_) {
      for (Frame& f : ring_) Retire(f);
      latest_ = {};
      captures_device_.Reset();
      for (Slot& s : slots_) {
        if (s.output) retired_.push_back({std::move(s.output), now});
        s.output.Reset();
        s.frame = {};
      }
    }
    std::erase_if(retired_, [&](const Retired& r) { return now - r.tick > 2000; });
  }
  // The device goes: nothing here may outlive it.
  void Release() {
    std::lock_guard guard(lock_);
    if (fence_ && fence_->GetCompletedValue() < fence_value_ && SUCCEEDED(fence_->SetEventOnCompletion(fence_value_, event_)))
      WaitForSingleObject(event_, 1000);
    Reset();
    for (Frame& f : ring_) f = {};
    latest_ = {};
    captures_device_.Reset();
    retired_.clear();
  }

 private:
  static constexpr size_t kSlots = 6;
  struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Resource> output;
    Frame frame;  // kept until the GPU is done with it
    uint64_t done = 0;
  };
  struct Retired {
    ComPtr<ID3D12Resource> texture;
    uint64_t tick;
  };
  void Retire(Frame& f) {
    const uint64_t now = GetTickCount64();
    if (f.depth) retired_.push_back({f.depth, now});
    if (f.motion) retired_.push_back({f.motion, now});
    f = {};
  }
  bool Copy(ID3D12Device* device, ID3D12GraphicsCommandList* list, ComPtr<ID3D12Resource>& copy, ID3D12Resource* source,
            D3D12_RESOURCE_STATES state) {
    using namespace internal;
    if (source == nullptr) return true;
    const D3D12_RESOURCE_DESC d = source->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.MipLevels != 1 || d.DepthOrArraySize != 1)
      return false;
    const DXGI_FORMAT format = FormatsOf(d.Format).copy;
    if (copy) {
      const D3D12_RESOURCE_DESC c = copy->GetDesc();
      if (c.Width != d.Width || c.Height != d.Height || c.Format != format) {
        retired_.push_back({std::move(copy), GetTickCount64()});
        copy.Reset();
      }
    }
    if (!copy) copy = Texture(device, d.Width, d.Height, format, D3D12_RESOURCE_FLAG_NONE, kRest);
    if (!copy) return false;
    Barrier(list, copy.Get(), kRest, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(list, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(copy.Get(), source);
    Barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    Barrier(list, copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRest);
    return true;
  }
  void Reset() {
    for (Slot& s : slots_) s = {};
    list_.Reset();
    heap_.Reset();
    pipeline_.Reset();
    root_.Reset();
    fence_.Reset();
    device_.Reset();
    fence_value_ = 0;
    problem_ = Problem::kNone;
  }
  bool Prepare() {
    if (list_) return true;
    using namespace internal;
    const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    // From d3d12.dll at run time: every target that builds addon.cpp links without d3d12.lib.
    const auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
    ComPtr<ID3DBlob> code, blob, errors;
    if (compile == nullptr || serialize == nullptr ||
        FAILED(compile(kShader, sizeof(kShader) - 1, "layer_view", nullptr, nullptr, "main", "cs_5_0",
                       D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
      if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
      return false;
    }
    const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
                                              {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2}};
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0, 0, sizeof(Params) / 4};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC desc{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_))))
      return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = root_.Get();
    pso.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device_->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline_)))) return false;
    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * 3,
                                          D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&heap_))) ||
        FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
      return false;
    for (Slot& s : slots_)
      if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)))) return false;
    if (event_ == nullptr) event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event_ == nullptr) return false;
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots_[0].allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&list_))))
      return false;
    list_->Close();
    return true;
  }

  std::mutex lock_;
  ComPtr<ID3D12Device> captures_device_, device_;
  Frame ring_[4];
  size_t ring_next_ = 0;
  Frame latest_;
  std::vector<Retired> retired_;
  ComPtr<ID3D12RootSignature> root_;
  ComPtr<ID3D12PipelineState> pipeline_;
  ComPtr<ID3D12DescriptorHeap> heap_;
  ComPtr<ID3D12GraphicsCommandList> list_;
  ComPtr<ID3D12Fence> fence_;
  uint64_t fence_value_ = 0;
  HANDLE event_ = nullptr;
  Slot slots_[kSlots];
  size_t next_ = 0;
  Problem problem_ = Problem::kNone;
};
}  // namespace mfgunlock::layerview
