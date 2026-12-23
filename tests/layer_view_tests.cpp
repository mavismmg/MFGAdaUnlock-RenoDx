// SPDX-License-Identifier: MIT
// 2.0.0: the depth and motion view (layer_view.hpp), drawn on Windows' software device with the debug layer when it
// is installed: the colours at known depths and motions, each back-buffer format, a compute list, and no errors.
#include "../src/addons/mfgunlock/layer_view.hpp"

#include <d3d12sdklayers.h>
#include <dxgi1_4.h>

#include <cstdio>
#include <functional>

namespace lv = mfgunlock::layerview;
using Microsoft::WRL::ComPtr;
static int failures = 0;
#define EXPECT(condition)                                        \
  do {                                                           \
    if (!(condition)) {                                          \
      std::printf("FAILED line %d: %s\n", __LINE__, #condition); \
      ++failures;                                                \
    }                                                            \
  } while (0)

static constexpr UINT kW = 640, kH = 360, kIw = 320, kIh = 180;

struct Gpu {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12Fence> fence;
  UINT64 value = 0;
  void Wait() {
    queue->Signal(fence.Get(), ++value);
    while (fence->GetCompletedValue() < value) Sleep(0);
  }
  ComPtr<ID3D12Resource> Buffer(UINT64 size, D3D12_HEAP_TYPE type) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES heap{type};
    ComPtr<ID3D12Resource> b;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                    type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ
                                                                   : D3D12_RESOURCE_STATE_COPY_DEST,
                                    nullptr, IID_PPV_ARGS(&b));
    return b;
  }
  // Records on a list of `type` and waits for it (a compute list on its own queue).
  template <class F>
  void Run(D3D12_COMMAND_LIST_TYPE type, F&& record) {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandQueue> own;
    device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator));
    device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    record(list.Get());
    EXPECT(SUCCEEDED(list->Close()));
    ID3D12CommandList* lists[] = {list.Get()};
    ID3D12CommandQueue* q = queue.Get();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
      const D3D12_COMMAND_QUEUE_DESC desc{type};
      device->CreateCommandQueue(&desc, IID_PPV_ARGS(&own));
      q = own.Get();
    }
    q->ExecuteCommandLists(1, lists);
    q->Signal(fence.Get(), ++value);
    while (fence->GetCompletedValue() < value) Sleep(0);
  }
};

struct Pixel {
  float r, g, b;
};
static float Half(uint16_t h) {
  const int e = (h >> 10) & 31, m = h & 1023;
  const float v = e == 0 ? std::ldexp(float(m), -24) : std::ldexp(float(m + 1024), e - 25);
  return h & 0x8000 ? -v : v;
}

int main() {
  Gpu gpu;
  ComPtr<ID3D12Debug> debug;
  const bool layer = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
  if (layer) debug->EnableDebugLayer();
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter> warp;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
      FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu.device)))) {
    std::printf("no software D3D12 device\n");
    return 1;
  }
  const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  gpu.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue));
  gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence));
  ComPtr<ID3D12InfoQueue> info;
  gpu.device.As(&info);

  // Inverted depth: left third near (1), the middle 0.01, right third the far plane (0). Motion: the left half was 20
  // screen pixels to the left a frame ago (it moves right), the right half still.
  constexpr UINT kPitch = 1280;
  auto upload = gpu.Buffer(kPitch * kIh * 2, D3D12_HEAP_TYPE_UPLOAD);
  uint8_t* bytes = nullptr;
  upload->Map(0, nullptr, reinterpret_cast<void**>(&bytes));
  for (UINT y = 0; y < kIh; ++y)
    for (UINT x = 0; x < kIw; ++x) {
      const float depth = x < kIw / 3 ? 1.f : x < kIw * 2 / 3 ? 0.01f : 0.f;
      std::memcpy(bytes + y * kPitch + x * 4, &depth, 4);
      const int16_t motion[2] = {int16_t(x < kIw / 2 ? -20 * 32767 / 64 : 0), 0};  // SNORM: -20/64
      std::memcpy(bytes + kPitch * kIh + y * kPitch + x * 4, motion, 4);
    }
  upload->Unmap(0, nullptr);
  const auto make = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, UINT w, UINT h, D3D12_RESOURCE_STATES state) {
    return lv::internal::Texture(gpu.device.Get(), w, h, format, flags, state);
  };
  auto depth = make(DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, kIw, kIh, D3D12_RESOURCE_STATE_COPY_DEST);
  auto motion = make(DXGI_FORMAT_R16G16_SNORM, D3D12_RESOURCE_FLAG_NONE, kIw, kIh, D3D12_RESOURCE_STATE_COPY_DEST);
  EXPECT(depth && motion);
  gpu.Run(D3D12_COMMAND_LIST_TYPE_DIRECT, [&](ID3D12GraphicsCommandList* l) {
    for (int i = 0; i < 2; ++i) {
      D3D12_TEXTURE_COPY_LOCATION to{(i ? motion : depth).Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      from.PlacedFootprint = {UINT64(i) * kPitch * kIh, {i ? DXGI_FORMAT_R16G16_SNORM : DXGI_FORMAT_R32_FLOAT, kIw, kIh, 1, kPitch}};
      l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    lv::internal::Barrier(l, depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    lv::internal::Barrier(l, motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  });

  lv::View view;
  lv::Frame inputs;
  inputs.inverted = true;
  inputs.motion_x = 64.f / kW;  // the stored value to the screen's 0..1
  inputs.motion_y = 64.f / kH;
  inputs.source = lv::Source::kFrameGeneration;
  lv::Frame none;
  EXPECT(!view.Latest(none));

  // The view only takes inputs of the last 250 ms, and the software device can need longer than that to compile a
  // format's pipeline: every draw gets fresh ones, as a game gives them each frame.
  std::function<void()> capture;
  const auto draw = [&](DXGI_FORMAT format, lv::Mode mode, lv::Encoding encoding, std::vector<Pixel>& out, bool drawn = true) {
    auto back = make(format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kW, kH, D3D12_RESOURCE_STATE_PRESENT);
    capture();
    lv::Frame frame;
    EXPECT(view.Latest(frame));
    EXPECT(view.Draw(gpu.queue.Get(), back.Get(), D3D12_RESOURCE_STATE_PRESENT, mode, encoding, frame) == drawn);
    gpu.Wait();
    if (!drawn) return;
    const UINT texel = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4, pitch = (kW * texel + 255) & ~255u;
    auto read = gpu.Buffer(UINT64(pitch) * kH, D3D12_HEAP_TYPE_READBACK);
    gpu.Run(D3D12_COMMAND_LIST_TYPE_DIRECT, [&](ID3D12GraphicsCommandList* l) {
      lv::internal::Barrier(l, back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from{back.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION to{read.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      to.PlacedFootprint = {0, {format, kW, kH, 1, pitch}};
      l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    });
    out.resize(kW * kH);
    const uint8_t* data = nullptr;
    read->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&data)));
    for (UINT y = 0; y < kH; ++y)
      for (UINT x = 0; x < kW; ++x) {
        const uint8_t* t = data + y * pitch + x * texel;
        Pixel& p = out[y * kW + x];
        if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
          uint16_t h[3];
          std::memcpy(h, t, 6);
          p = {Half(h[0]), Half(h[1]), Half(h[2])};
        } else if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
          uint32_t v;
          std::memcpy(&v, t, 4);
          p = {(v & 1023) / 1023.f, ((v >> 10) & 1023) / 1023.f, ((v >> 20) & 1023) / 1023.f};
        } else if (format == DXGI_FORMAT_B8G8R8A8_UNORM) {
          p = {t[2] / 255.f, t[1] / 255.f, t[0] / 255.f};
        } else {
          p = {t[0] / 255.f, t[1] / 255.f, t[2] / 255.f};
        }
      }
    read->Unmap(0, nullptr);
  };
  const auto near_to = [](Pixel p, float r, float g, float b) {
    return std::fabs(p.r - r) < 0.02f && std::fabs(p.g - g) < 0.02f && std::fabs(p.b - b) < 0.02f;
  };
  const auto at = [](const std::vector<Pixel>& p, UINT x, UINT y) { return p[y * kW + x]; };

  capture = [&] {
    gpu.Run(D3D12_COMMAND_LIST_TYPE_DIRECT, [&](ID3D12GraphicsCommandList* l) {
      EXPECT(view.Capture(l, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, motion.Get(),
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, inputs));
    });
  };
  std::vector<Pixel> p;
  for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM}) {
    draw(format, lv::Mode::kDepth, lv::Encoding::kSdr, p);
    EXPECT(near_to(at(p, 100, 100), 0.95f, 0.12f, 0.08f));  // near: red
    EXPECT(near_to(at(p, 320, 100), 0.20f, 0.80f, 0.25f));  // two decades away: the ramp's middle, green
    EXPECT(near_to(at(p, 600, 100), 0.f, 0.f, 0.f));        // the far plane: black
    draw(format, lv::Mode::kMotion, lv::Encoding::kSdr, p);
    // Between needles: moving right is red, 20 pixels far (1 - e^-2.5); still is black.
    unsigned red = 0, black = 0;
    for (UINT y = 40; y < 320; ++y) {
      for (UINT x = 40; x < 280; ++x) red += near_to(at(p, x, y), 0.918f, 0.f, 0.f);
      for (UINT x = 360; x < 600; ++x) black += near_to(at(p, x, y), 0.f, 0.f, 0.f);
    }
    EXPECT(red > 280u * 240u / 2 && black > 280u * 240u / 2);
  }
  // Both: depth on the left, motion on the right, white between.
  draw(DXGI_FORMAT_R8G8B8A8_UNORM, lv::Mode::kBoth, lv::Encoding::kSdr, p);
  EXPECT(near_to(at(p, 100, 100), 0.95f, 0.12f, 0.08f) && near_to(at(p, 320, 100), 1.f, 1.f, 1.f));
  // HDR: white is 160 nits: 2.0 in scRGB, about 0.55 in PQ.
  draw(DXGI_FORMAT_R16G16B16A16_FLOAT, lv::Mode::kBoth, lv::Encoding::kScRgb, p);
  EXPECT(near_to(at(p, 320, 100), 2.f, 2.f, 2.f));
  draw(DXGI_FORMAT_R10G10B10A2_UNORM, lv::Mode::kBoth, lv::Encoding::kPq, p);
  EXPECT(at(p, 320, 100).r > 0.53f && at(p, 320, 100).r < 0.57f);

  // Frame generation's call on a compute list, without motion vectors: stripes there.
  gpu.Run(D3D12_COMMAND_LIST_TYPE_DIRECT, [&](ID3D12GraphicsCommandList* l) {
    lv::internal::Barrier(l, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  });
  inputs.inverted = false;
  capture = [&] {
    gpu.Run(D3D12_COMMAND_LIST_TYPE_COMPUTE, [&](ID3D12GraphicsCommandList* l) {
      EXPECT(view.Capture(l, depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, D3D12_RESOURCE_STATE_COMMON, inputs));
    });
  };
  draw(DXGI_FORMAT_R8G8B8A8_UNORM, lv::Mode::kBoth, lv::Encoding::kSdr, p);
  EXPECT(near_to(at(p, 100, 100), 0.f, 0.f, 0.f));  // not inverted: 1 is the far plane
  EXPECT(near_to(at(p, 500, 100), 0.1f, 0.1f, 0.1f) || near_to(at(p, 500, 100), 0.2f, 0.2f, 0.2f));
  // A back buffer it cannot draw over is left alone; the next one works again.
  draw(DXGI_FORMAT_R11G11B10_FLOAT, lv::Mode::kDepth, lv::Encoding::kSdr, p, false);
  EXPECT(view.problem() == lv::Problem::kFormat);
  draw(DXGI_FORMAT_R8G8B8A8_UNORM, lv::Mode::kDepth, lv::Encoding::kSdr, p);
  EXPECT(view.problem() == lv::Problem::kNone);
  view.Collect(false);
  EXPECT(!view.Latest(none));
  view.Release();

  if (info) {
    for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
      SIZE_T size = 0;
      info->GetMessage(i, nullptr, &size);
      std::vector<uint8_t> storage(size);
      auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
      info->GetMessage(i, message, &size);
      if (message->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
      std::printf("debug layer: %s\n", message->pDescription);
      ++failures;
    }
  }
  if (failures) std::printf("%d failure(s)\n", failures);
  else std::printf("layer_view: ok (debug layer %s)\n", info ? "on" : "not installed");
  return failures ? 1 : 0;
}
