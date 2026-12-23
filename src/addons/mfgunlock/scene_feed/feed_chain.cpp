// SPDX-License-Identifier: MIT
// 1.13.1: the swap chains of the scene feed's DLSS-G route.
//
// The game's swap chain creation is taken over in ReShade's own factory class, as sl_host.hpp does: the game's chain is
// Streamline's (created on ReShade's factory, so ReShade presents every frame, generated ones included), and the game
// gets a thin proxy over it that hands each of its frames to the feed. A DirectX 11 game's creation goes to the feed's
// DirectX 12 bridge, whose presentation chain comes back through here.
//
// The scaled output, the HDR10 output of an FP16 game and the order of the calls around a present and a resize are
// MFG-Unlocker's (dashdogy, MIT; overlay_dxgi_proxy.cpp, see PROVENANCE.md).
#include "feed_host.hpp"

#include "overlay_back_buffers.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "scene_feed/live.h"
#include "scene_feed/live_host.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/seat_dlssg.h"
#include "single_module.h"

#include <MinHook.h>
#include <d3d11.h>
#include <d3d12.h>
#include <intrin.h>
#include <psapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdarg>
#include <iterator>
#include <mutex>
#include <new>
#include <string>

namespace mfgunlock::scenefeed {
namespace {
using Microsoft::WRL::ComPtr;
using single_overlay::InternalScope;
namespace live = ::scene_feed::live;
namespace seat = ::scene_feed::seat_dlssg;
using live_seat = ::scene_feed::live_policy::Seat;

using CreateHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                 const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using CreateLegacyFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
CreateHwndFn g_real_hwnd = nullptr;
CreateLegacyFn g_real_legacy = nullptr;
thread_local bool t_creating = false;  // Streamline is creating the chain under ours on this thread
std::atomic<const char*> g_why{""};
std::atomic<int> g_chains{0};
std::atomic_bool g_fp16_refused{false};

void Log(const wchar_t* format, ...) noexcept {
  wchar_t line[700]{};
  va_list arguments;
  va_start(arguments, format);
  _vsnwprintf_s(line, std::size(line), _TRUNCATE, format, arguments);
  va_end(arguments);
  single_module::Log((std::wstring(L"SCENEFEED_CHAIN ") + line).c_str());
}

// ---- the size and format the chain presents at
bool DisplaySize(HWND window, UINT& width, UINT& height) noexcept {
  width = height = 0;
  const HMONITOR monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  if (!monitor || !GetMonitorInfoW(monitor, &info) || !EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode))
    return false;
  width = mode.dmPelsWidth;
  height = mode.dmPelsHeight;
  return width && height;
}
bool FullscreenWindow(HWND window, bool exclusive) noexcept {
  if (exclusive) return true;
  if (!window) return false;
  const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
  return !(style & WS_CHILD) && (style & WS_CAPTION) != WS_CAPTION;
}
::scene_feed::live_policy::OutputPlan SceneOutput(bool capable, HWND window, bool exclusive, UINT width, UINT height) noexcept {
  UINT display_width = 0, display_height = 0;
  const bool allowed = capable && FullscreenWindow(window, exclusive) && DisplaySize(window, display_width, display_height);
  return ::scene_feed::live_policy::PlanOutput(allowed, width, height, display_width, display_height);
}
// A borderless window that sized itself to the game's resolution covers the display the chain now presents at.
void CoverDisplay(HWND window, bool exclusive) noexcept {
  if (exclusive || !window || !IsWindow(window)) return;
  const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  RECT now{};
  if (!monitor || !GetMonitorInfoW(monitor, &info) || !GetWindowRect(window, &now) || EqualRect(&now, &info.rcMonitor)) return;
  const RECT& display = info.rcMonitor;
  SetWindowPos(window, nullptr, display.left, display.top, display.right - display.left, display.bottom - display.top,
               SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}
// DLSS-G generates nothing on FP16 (scRGB): such a game's chain is HDR10, its frame encoded on the way.
bool Hdr10Chain(DXGI_FORMAT format) noexcept {
  return format == DXGI_FORMAT_R16G16B16A16_FLOAT && live::Config().hdr10;
}

// ---- the game's chain: Streamline's, with the feed's calls around it
class SeatChain final : public IDXGISwapChain4 {
 public:
  SeatChain(IDXGISwapChain1* streamline, IUnknown* queue, bool scale_output) noexcept
      : real_(streamline), queue_(queue), scale_output_(scale_output) {
    real_.As(&real2_);
    real_.As(&real3_);
    real_.As(&real4_);
    single_overlay::native::Unwrap(queue, native_queue_);
    g_chains.fetch_add(1);
  }
  bool Usable() const noexcept { return real3_ && native_queue_; }
  void Start(const DXGI_SWAP_CHAIN_DESC1* game, bool hdr10) noexcept {
    hdr10_ = hdr10;
    if (game != nullptr) StartScaled(*game);
  }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
    if (object == nullptr) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDXGIObject) || iid == __uuidof(IDXGIDeviceSubObject) ||
        iid == __uuidof(IDXGISwapChain) || iid == __uuidof(IDXGISwapChain1) || (iid == __uuidof(IDXGISwapChain2) && real2_) ||
        (iid == __uuidof(IDXGISwapChain3) && real3_) || (iid == __uuidof(IDXGISwapChain4) && real4_)) {
      *object = static_cast<IDXGISwapChain4*>(this);
      AddRef();
      return S_OK;
    }
    return real_->QueryInterface(iid, object);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return references_.fetch_add(1) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = references_.fetch_sub(1) - 1;
    if (left == 0) delete this;
    return left;
  }

  // IDXGIObject, IDXGIDeviceSubObject
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override { return real_->SetPrivateData(name, size, data); }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* object) override { return real_->SetPrivateDataInterface(name, object); }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override { return real_->GetPrivateData(name, size, data); }
  HRESULT STDMETHODCALLTYPE GetParent(REFIID iid, void** parent) override { return real_->GetParent(iid, parent); }
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** device) override { return real_->GetDevice(iid, device); }

  // IDXGISwapChain
  HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override {
    return Frame(flags, nullptr, [&](const DXGI_PRESENT_PARAMETERS*) { return real_->Present(sync, flags); });
  }
  HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID iid, void** surface) override {
    return buffers_.Active() ? buffers_.Get(index, iid, surface) : real_->GetBuffer(index, iid, surface);
  }
  HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override {
    if (!live::Resizing(real_.Get())) return DXGI_ERROR_WAS_STILL_DRAWING;
    const HRESULT hr = real_->SetFullscreenState(fullscreen, target);
    live::Resized(real_.Get(), hr);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override { return real_->GetFullscreenState(fullscreen, target); }
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override {
    const HRESULT hr = real_->GetDesc(desc);
    if (SUCCEEDED(hr) && desc != nullptr && buffers_.Active()) {
      const DXGI_SWAP_CHAIN_DESC1 game = buffers_.Desc();
      desc->BufferDesc.Width = game.Width;
      desc->BufferDesc.Height = game.Height;
      desc->BufferDesc.Format = game.Format;
      desc->BufferCount = game.BufferCount;
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override {
    return Resize(count, width, height, format, flags, nullptr, nullptr);
  }
  HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* mode) override {
    // While the chain presents at the display's size, a smaller display mode is not what the game needs.
    if (Scaled()) return S_OK;
    return real_->ResizeTarget(mode);
  }
  HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override { return real_->GetContainingOutput(output); }
  HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* statistics) override { return real_->GetFrameStatistics(statistics); }
  HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override { return real_->GetLastPresentCount(count); }

  // IDXGISwapChain1
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override {
    const HRESULT hr = real_->GetDesc1(desc);
    if (SUCCEEDED(hr) && desc != nullptr && buffers_.Active()) *desc = buffers_.Desc();
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override { return real_->GetFullscreenDesc(desc); }
  HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override { return real_->GetHwnd(window); }
  HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID iid, void** window) override { return real_->GetCoreWindow(iid, window); }
  HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override {
    return Frame(flags, parameters, [&](const DXGI_PRESENT_PARAMETERS* mapped) {
      return real_->Present1(sync, flags, mapped);
    });
  }
  BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return real_->IsTemporaryMonoSupported(); }
  HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override { return real_->GetRestrictToOutput(output); }
  HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override { return real_->SetBackgroundColor(color); }
  HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override { return real_->GetBackgroundColor(color); }
  HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override { return real_->SetRotation(rotation); }
  HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override { return real_->GetRotation(rotation); }

  // IDXGISwapChain2
  HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override { return real2_->SetSourceSize(width, height); }
  HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override { return real2_->GetSourceSize(width, height); }
  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override { return real2_->SetMaximumFrameLatency(latency); }
  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override { return real2_->GetMaximumFrameLatency(latency); }
  HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return real2_->GetFrameLatencyWaitableObject(); }
  HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override { return real2_->SetMatrixTransform(matrix); }
  HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override { return real2_->GetMatrixTransform(matrix); }

  // IDXGISwapChain3
  UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
    return buffers_.Active() ? buffers_.Index() : real3_->GetCurrentBackBufferIndex();
  }
  HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE space, UINT* support) override {
    // The game's FP16 buffers take scRGB whatever the HDR10 chain under them says.
    if (Encoding() && support != nullptr && space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
      *support = DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;
      return S_OK;
    }
    return real3_->CheckColorSpaceSupport(space, support);
  }
  HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE space) override {
    game_space_ = space;
    if (Encoding()) {
      Hdr10ColorSpace();
      return S_OK;
    }
    const HRESULT hr = real3_->SetColorSpace1(space);
    if (SUCCEEDED(hr)) live::ColorSpace(real_.Get(), space);
    return hr;
  }
  HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                                           const UINT* masks, IUnknown* const* queues) override {
    return Resize(count, width, height, format, flags, masks, queues);
  }

  // IDXGISwapChain4
  HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* data) override { return real4_->SetHDRMetaData(type, size, data); }

 private:
  ~SeatChain() {
    live::Detach(real_.Get());
    seat::ChainReleased();
    if (buffers_.Active()) {
      buffers_.Drain();
      buffers_.ForgetChain();
    }
    buffers_.Destroy();
    g_chains.fetch_sub(1);
  }
  bool Scaled() const noexcept { return buffers_.Active() && buffers_.Scaled(); }
  bool Encoding() const noexcept { return hdr10_ && buffers_.Active() && buffers_.Encodes(); }

  // One frame of the game's: its picture into the chain's buffer (when it renders into buffers of ours), the feed's
  // depth, vectors and DLSS, the present, and the feed's bookkeeping.
  template <class Forward>
  HRESULT Frame(UINT flags, const DXGI_PRESENT_PARAMETERS* parameters, Forward&& forward) {
    if (flags & DXGI_PRESENT_TEST) return forward(parameters);
    std::lock_guard lock(present_);
    const bool updates = parameters && (parameters->DirtyRectsCount || parameters->pScrollRect || parameters->pScrollOffset);
    bool partial = updates;
    if (partial && parameters->DirtyRectsCount == 1 && parameters->pDirtyRects && !parameters->pScrollRect &&
        !parameters->pScrollOffset) {
      const RECT& r = parameters->pDirtyRects[0];
      DXGI_SWAP_CHAIN_DESC1 desc{};
      if (!r.left && !r.top && r.right > 0 && r.bottom > 0 && SUCCEEDED(GetDesc1(&desc)) && UINT(r.right) == desc.Width &&
          UINT(r.bottom) == desc.Height) {
        partial = false;
      }
    }
    single_overlay::proxy::BackBuffers::Update update;
    if (updates && buffers_.Active()) {
      const HRESULT mapped = buffers_.MapUpdate(real3_.Get(), *parameters, update);
      if (FAILED(mapped)) return mapped;
      parameters = &update.params;
    }
    UINT before = UINT_MAX;
    if (buffers_.Active()) {
      before = real3_->GetCurrentBackBufferIndex();
      if (!buffers_.Copy(real3_.Get(), partial ? parameters : nullptr) && partial) {
        live::PartialPresent(real_.Get());
        live::AfterPresent(real_.Get(), DXGI_ERROR_WAS_STILL_DRAWING);
        return DXGI_ERROR_WAS_STILL_DRAWING;
      }
    }
    if (partial) {
      live::PartialPresent(real_.Get());
    } else {
      SceneImage();
      live::BeforePresent(real_.Get(), native_queue_.Get(), live_seat::eDlssg);
    }
    if (callbacks().game_frame != nullptr) callbacks().game_frame();
    const HRESULT hr = forward(parameters);
    live::AfterPresent(real_.Get(), hr);
    if (before != UINT_MAX) buffers_.Presented(before, real3_->GetCurrentBackBufferIndex());
    return hr;
  }
  // The game's own frame, when it renders smaller than the chain presents: DLSS upscales it into the chain's buffer.
  void SceneImage() noexcept {
    live::SceneColor image{};
    ID3D12Resource* texture = nullptr;
    DXGI_SWAP_CHAIN_DESC1 game{};
    const bool copied = Scaled();
    // An FP16 frame encoded into an HDR10 chain is worked on in the chain's own buffer (only the fence is handed over).
    if (copied && buffers_.Current(texture, game, image.ready, image.readyValue) && !Encoding()) {
      image.texture = texture;
      image.state = D3D12_RESOURCE_STATE_PRESENT;
      image.width = game.Width;
      image.height = game.Height;
      image.format = game.Format;
    }
    live::PresentImage(real_.Get(), copied ? &image : nullptr);
  }
  void Hdr10ColorSpace() noexcept {
    HRESULT hr = E_FAIL;
    {
      const InternalScope internal;
      hr = real3_->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    }
    if (SUCCEEDED(hr)) live::ColorSpace(real_.Get(), DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    static std::atomic<unsigned> lines{0};
    if (lines.fetch_add(1) < 4) Log(L"the game's FP16 frames are encoded as HDR10: hr=0x%08lX", static_cast<unsigned long>(hr));
  }
  void LogSize(const wchar_t* what, UINT game_width, UINT game_height, UINT width, UINT height, const char* why) noexcept {
    static std::atomic<unsigned> lines{0};
    if (lines.fetch_add(1) < 16)
      Log(L"%ls: the game renders %ux%u, the chain presents %ux%u%hs%hs", what, game_width, game_height, width, height,
          why && *why ? "; " : "", why ? why : "");
  }
  void StartScaled(const DXGI_SWAP_CHAIN_DESC1& asked) noexcept {
    DXGI_SWAP_CHAIN_DESC1 chain{};
    if (FAILED(real_->GetDesc1(&chain))) return;
    DXGI_SWAP_CHAIN_DESC1 game = asked;
    if (!game.Width || !game.Height) {
      game.Width = chain.Width;
      game.Height = chain.Height;
    }
    if (!game.BufferCount) game.BufferCount = chain.BufferCount;
    std::string why;
    if (buffers_.CreateScaled(real_.Get(), queue_.Get(), game, why)) {
      LogSize(L"scaled", game.Width, game.Height, chain.Width, chain.Height, hdr10_ ? "FP16 encoded as HDR10" : "");
      if (hdr10_) Hdr10ColorSpace();
      if (game.Width == chain.Width && game.Height == chain.Height) return;
      HWND window = nullptr;
      real_->GetHwnd(&window);
      CoverDisplay(window, Exclusive());
      return;
    }
    const HRESULT hr = real_->ResizeBuffers(0, game.Width, game.Height, hdr10_ ? game.Format : DXGI_FORMAT_UNKNOWN, chain.Flags);
    hdr10_ = false;
    LogSize(L"not scaled", game.Width, game.Height, SUCCEEDED(hr) ? game.Width : chain.Width,
            SUCCEEDED(hr) ? game.Height : chain.Height, why.c_str());
  }
  bool Exclusive() noexcept {
    BOOL exclusive = FALSE;
    real_->GetFullscreenState(&exclusive, nullptr);
    return exclusive != FALSE;
  }
  HRESULT ResizeReal(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* masks,
                     IUnknown* const* queues) noexcept {
    if (!live::Resizing(real_.Get())) return DXGI_ERROR_WAS_STILL_DRAWING;
    const HRESULT hr = masks || queues ? real3_->ResizeBuffers1(count, width, height, format, flags, masks, queues)
                                       : real_->ResizeBuffers(count, width, height, format, flags);
    live::Resized(real_.Get(), hr);
    return hr;
  }
  HRESULT Resize(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* masks,
                 IUnknown* const* queues) noexcept {
    std::lock_guard lock(present_);
    HRESULT result = S_OK;
    if (ResizeScaled(count, width, height, format, flags, masks, queues, result)) return result;
    return ResizeReal(count, width, height, format, flags, masks, queues);
  }
  // The chain takes the display's size or the game's for the size asked, and the game's own buffers follow. False: the
  // game renders into the chain's buffers before and after, and the resize goes on as asked.
  bool ResizeScaled(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* masks,
                    IUnknown* const* queues, HRESULT& result) noexcept {
    DXGI_SWAP_CHAIN_DESC1 chain{};
    if (FAILED(real_->GetDesc1(&chain))) return false;
    const bool active = buffers_.Active();
    if (!active && !scale_output_ && !Hdr10Chain(format != DXGI_FORMAT_UNKNOWN ? format : chain.Format)) return false;
    DXGI_SWAP_CHAIN_DESC1 game = active ? buffers_.Desc() : chain;
    const UINT game_width = width ? width : active ? game.Width : 0, game_height = height ? height : active ? game.Height : 0;
    if (!game_width || !game_height) return false;
    const DXGI_FORMAT game_format = format != DXGI_FORMAT_UNKNOWN ? format : active ? game.Format : chain.Format;
    const bool encode = Hdr10Chain(game_format);
    HWND window = nullptr;
    real_->GetHwnd(&window);
    const bool exclusive = Exclusive();
    const auto output = SceneOutput(scale_output_, window, exclusive, game_width, game_height);
    const bool own = output.scaled || encode;
    if (!active && !own) return false;
    const DXGI_FORMAT chain_format = encode ? DXGI_FORMAT_R10G10B10A2_UNORM
                                            : format != DXGI_FORMAT_UNKNOWN ? format : hdr10_ ? game_format : DXGI_FORMAT_UNKNOWN;
    if (active) {
      if (!buffers_.Released()) {
        result = DXGI_ERROR_INVALID_CALL;
        return true;
      }
      if (!buffers_.Drain()) {
        result = DXGI_ERROR_WAS_STILL_DRAWING;
        return true;
      }
      buffers_.ForgetChain();
    }
    result = ResizeReal(count, output.width, output.height, chain_format, flags, masks, queues);
    if (FAILED(result)) return true;
    const bool was_hdr10 = hdr10_;
    hdr10_ = encode;
    if (!own) {
      buffers_.Destroy();
      LogSize(L"back at the game's size", game_width, game_height, output.width, output.height, "");
      if (was_hdr10) {
        const InternalScope internal;
        real3_->SetColorSpace1(game_space_);
      }
      return true;
    }
    DXGI_SWAP_CHAIN_DESC1 resized{};
    if (FAILED(real_->GetDesc1(&resized))) resized = chain;
    game.Width = game_width;
    game.Height = game_height;
    game.Format = encode ? game_format : resized.Format;
    game.BufferCount = resized.BufferCount;
    game.Flags = resized.Flags;
    std::string why;
    if (active ? buffers_.RecreateScaled(real_.Get(), game, why) : buffers_.CreateScaled(real_.Get(), queue_.Get(), game, why)) {
      LogSize(L"resized", game_width, game_height, resized.Width, resized.Height, encode ? "FP16 encoded as HDR10" : "");
      if (output.scaled) CoverDisplay(window, exclusive);
      if (encode) Hdr10ColorSpace();
      return true;
    }
    buffers_.Destroy();
    hdr10_ = false;
    result = ResizeReal(count, game_width, game_height, game_format, flags, masks, queues);
    LogSize(L"not scaled", game_width, game_height, game_width, game_height, why.c_str());
    return true;
  }

  std::atomic<ULONG> references_{1};
  ComPtr<IDXGISwapChain1> real_;  // Streamline's
  ComPtr<IDXGISwapChain2> real2_;
  ComPtr<IDXGISwapChain3> real3_;
  ComPtr<IDXGISwapChain4> real4_;
  ComPtr<IUnknown> queue_;  // as the game passed it (ReShade's wrapper)
  ComPtr<ID3D12CommandQueue> native_queue_;
  std::recursive_mutex present_;
  single_overlay::proxy::BackBuffers buffers_;
  bool scale_output_ = false, hdr10_ = false;
  DXGI_COLOR_SPACE_TYPE game_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
};

// ---- creation
// The creation comes from Streamline (its interposer or one of its plug-ins): the chain under ours.
bool FromStreamline(void* return_address) noexcept {
  HMODULE caller = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          static_cast<LPCWSTR>(return_address), &caller) || caller == nullptr)
    return false;
  wchar_t path[MAX_PATH * 2]{};
  if (!GetModuleFileNameW(caller, path, DWORD(std::size(path)))) return false;
  const wchar_t* const name = wcsrchr(path, L'\\');
  return (name != nullptr && _wcsnicmp(name + 1, L"sl.", 3) == 0) || GetProcAddress(caller, "slGetPluginFunction") != nullptr;
}
bool CreateSeatChain(IDXGIFactory2* factory, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** chain) noexcept {
  const auto refuse = [](const char* step, HRESULT hr) {
    g_why = step;
    Log(L"DLSS-G chain not created: %hs (0x%08lX)", step, static_cast<unsigned long>(hr));
    return false;
  };
  if (single_overlay::native::InsideLoader()) return refuse("loader_lock", S_OK);
  IDXGIFactory2* upgraded = factory;
  if (!seat::UpgradeFactory(&upgraded) || upgraded == nullptr || upgraded == factory) return refuse("upgrade_factory", S_OK);
  ComPtr<IDXGIFactory2> streamline;
  streamline.Attach(upgraded);

  const char* dlss_why = "";
  const bool capable = live::Config().scaleOutput && live::Config().dlss && seat::DlssAvailable(dlss_why);
  const auto plan = SceneOutput(capable, window, fullscreen && !fullscreen->Windowed, desc.Width, desc.Height);
  DXGI_SWAP_CHAIN_DESC1 chain_desc = desc;
  if (plan.scaled) {
    chain_desc.Width = plan.width;
    chain_desc.Height = plan.height;
  }
  const bool hdr10 = Hdr10Chain(desc.Format);
  g_fp16_refused = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && !hdr10;
  if (hdr10) chain_desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;

  const uint64_t changes = callbacks().format_changes ? callbacks().format_changes() : 0;
  ComPtr<IDXGISwapChain1> created;
  if (callbacks().before_chain != nullptr) callbacks().before_chain();
  t_creating = true;
  HRESULT hr;
  {
    const seat::PresentQueues present_queues(queue);
    hr = streamline->CreateSwapChainForHwnd(seat::CreationQueue(queue), window, &chain_desc, fullscreen, output, &created);
  }
  t_creating = false;
  if (FAILED(hr) || !created) return refuse("create", hr);
  if (callbacks().format_changes && callbacks().format_changes() != changes) {
    created.Reset();
    return refuse("format_changed_by_another_addon", S_OK);
  }
  auto* made = new (std::nothrow) SeatChain(created.Get(), queue, capable);
  if (made == nullptr) return refuse("allocation", E_OUTOFMEMORY);
  if (!made->Usable()) {
    made->Release();
    return refuse("swap_chain_interface", E_NOINTERFACE);
  }
  made->Start(plan.scaled || hdr10 ? &desc : nullptr, hdr10);
  DXGI_SWAP_CHAIN_DESC1 actual{};
  if (FAILED(created->GetDesc1(&actual))) actual = chain_desc;
  seat::ChainCreated(created.Get(), actual.Width, actual.Height);
  g_why = "";
  Log(L"DLSS-G chain created: %ux%u format %u, the game's %ux%u format %u", actual.Width, actual.Height, unsigned(actual.Format),
      desc.Width, desc.Height, unsigned(desc.Format));
  *chain = made;
  return true;
}
// True: *chain is the game's chain.
bool Take(IDXGIFactory* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
          const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** chain) noexcept {
  try {
    ComPtr<ID3D11Device> d3d11;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d3d11)))) {
      IDXGISwapChain* bridged = nullptr;
      HRESULT hr = E_FAIL;
      if (!Create11(factory, device, window, desc, fullscreen, &bridged, hr) || bridged == nullptr) return false;
      const HRESULT asked = bridged->QueryInterface(IID_PPV_ARGS(chain));
      bridged->Release();
      return SUCCEEDED(asked);
    }
    ComPtr<ID3D12CommandQueue> native;
    if (!single_overlay::native::Unwrap(device, native) || !native) return false;
    if (live::SeatForD3D12(native.Get(), window, desc) != live_seat::eDlssg) return false;
    ComPtr<IDXGIFactory2> factory2;
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory2)))) return false;
    return CreateSeatChain(factory2.Get(), device, window, desc, fullscreen, output, chain);
  } catch (...) {
    return false;
  }
}
bool Passes(void* return_address, IUnknown* device) noexcept {
  return t_creating || single_overlay::gInsideOverlay || device == nullptr || !Wanted() || FromStreamline(return_address);
}
HRESULT STDMETHODCALLTYPE CreateForHwnd(IDXGIFactory2* self, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
                                        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output,
                                        IDXGISwapChain1** chain) {
  if (window != nullptr && desc != nullptr && chain != nullptr && !Passes(_ReturnAddress(), device) &&
      Take(self, device, window, *desc, fullscreen, output, chain))
    return S_OK;
  return g_real_hwnd(self, seat::PresentQueues::Wrapped(device), window, desc, fullscreen, output, chain);
}
HRESULT STDMETHODCALLTYPE CreateLegacy(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** chain) {
  if (desc != nullptr && desc->OutputWindow != nullptr && chain != nullptr && !Passes(_ReturnAddress(), device)) {
    DXGI_SWAP_CHAIN_DESC1 modern{};
    modern.Width = desc->BufferDesc.Width;
    modern.Height = desc->BufferDesc.Height;
    modern.Format = desc->BufferDesc.Format;
    modern.SampleDesc = desc->SampleDesc;
    modern.BufferUsage = desc->BufferUsage;
    modern.BufferCount = desc->BufferCount;
    modern.Scaling = DXGI_SCALING_STRETCH;
    modern.SwapEffect = desc->SwapEffect;
    modern.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    modern.Flags = desc->Flags;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC full{};
    full.RefreshRate = desc->BufferDesc.RefreshRate;
    full.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
    full.Scaling = desc->BufferDesc.Scaling;
    full.Windowed = desc->Windowed;
    IDXGISwapChain1* made = nullptr;
    if (Take(self, device, desc->OutputWindow, modern, &full, nullptr, &made)) {
      *chain = made;
      return S_OK;
    }
  }
  return g_real_legacy(self, seat::PresentQueues::Wrapped(device), desc, chain);
}
// ReShade's module, under whatever name it was installed.
HMODULE ReShadeModule() noexcept {
  HMODULE modules[1024];
  DWORD bytes = 0;
  if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return nullptr;
  for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < std::size(modules); ++i)
    if (GetProcAddress(modules[i], "ReShadeRegisterAddon") && GetProcAddress(modules[i], "CreateDXGIFactory2")) return modules[i];
  return nullptr;
}
}  // namespace

bool InstallFactoryHooks() noexcept {
  static const bool installed = [] {
    HMODULE self = nullptr;  // the detours stay for the process
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&InstallFactoryHooks), &self);
    HMODULE dxgi = ReShadeModule();
    if (dxgi == nullptr) dxgi = single_module::LoadSystemModule(L"dxgi.dll");
    using CreateFactoryFn = HRESULT(WINAPI*)(UINT, REFIID, void**);
    const auto create = dxgi ? reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
    ComPtr<IDXGIFactory2> factory;
    {
      const InternalScope internal;
      if (create == nullptr || FAILED(create(0, IID_PPV_ARGS(&factory)))) return false;
    }
    void** const table = *reinterpret_cast<void***>(factory.Get());
    const MH_STATUS ready = MH_Initialize();
    if (ready != MH_OK && ready != MH_ERROR_ALREADY_INITIALIZED) return false;
    const auto hook = [](void* target, void* detour, void** original) {
      return MH_CreateHook(target, detour, original) == MH_OK && MH_EnableHook(target) == MH_OK;
    };
    const bool hwnd = hook(table[15], reinterpret_cast<void*>(&CreateForHwnd), reinterpret_cast<void**>(&g_real_hwnd));
    const bool legacy = hook(table[10], reinterpret_cast<void*>(&CreateLegacy), reinterpret_cast<void**>(&g_real_legacy));
    Log(L"swap chain creation taken over: ForHwnd=%d legacy=%d", hwnd, legacy);
    if (!hwnd || !legacy) g_why = "factory_hook";
    return hwnd && legacy;
  }();
  return installed;
}
bool Fp16Refused() noexcept { return g_fp16_refused.load(); }
const char* ChainWhy() noexcept { return g_why.load(); }
bool SeatChainUp() noexcept { return g_chains.load() > 0; }
}  // namespace mfgunlock::scenefeed

namespace scene_feed::live_host {
HRESULT CreatePresentChain(IDXGIFactory2* factory, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain1** chain) noexcept {
  // Through the hooked creation, like a DirectX 12 game's own: the seat takes it and ReShade attaches.
  return factory->CreateSwapChainForHwnd(queue, window, &desc, fullscreen, nullptr, chain);
}
HRESULT CreateHiddenChain(IDXGIFactory2* factory, IUnknown* device, HWND hidden, const DXGI_SWAP_CHAIN_DESC1& desc,
                          IDXGISwapChain1** chain) noexcept {
  const single_overlay::InternalScope internal;
  Microsoft::WRL::ComPtr<IDXGIFactory2> native;
  Microsoft::WRL::ComPtr<ID3D11Device> native_device;
  if (!single_overlay::native::Unwrap(factory, native) || !single_overlay::native::Unwrap(device, native_device)) return E_NOINTERFACE;
  return native->CreateSwapChainForHwnd(native_device.Get(), hidden, &desc, nullptr, nullptr, chain);
}
}  // namespace scene_feed::live_host
