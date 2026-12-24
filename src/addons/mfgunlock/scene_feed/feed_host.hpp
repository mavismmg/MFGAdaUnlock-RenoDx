// SPDX-License-Identifier: MIT
#pragma once
// 2.0.0: DLSS and frame generation in games without DLSS.
//
// vendor/ is the scene feed of MFG-Unlocker (dashdogy, MIT; see PROVENANCE.md). It finds the depth, the motion
// vectors and the camera of a game that never hands them over, or reads them from the game's own FSR or XeSS calls,
// and feeds a private Streamline (DLSS-G, with DLSS Super Resolution or DLAA) or MFG Unlock's XeMFG output. This file
// is what the rest of MFG Unlock sees of it: plain types only, because the feed is built with names of its own
// (shim/rename.h).
//
// Who serves which game, with "Add frame generation" on:
//   - the game has its own DLSS Frame Generation: nobody here;
//   - the game has DLSS Super Resolution (its DLL is in the game's folder or loaded) in DirectX 12 or Vulkan:
//     sl_host.hpp or xemfg/sl_vulkan.cpp, which read the game's DLSS calls, and in DirectX 12 its FSR and XeSS calls
//     too (UpscalerCall);
//   - any other DirectX 11, DirectX 12 or Vulkan game: the feed (Wanted()). A DirectX 11 game's own DLSS keeps
//     running and the feed reads its calls (OnNgxEvaluate11).
//
// ReShade wraps the D3D12 device, queue and lists. The feed records on native objects only; a wrapped queue is used
// for one thing, creating the swap chain, so that ReShade (and the panel with it) attaches to it.
#include <windows.h>

#include <dxgi1_6.h>

#include <cstdint>
#include <string>

struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace mfgunlock::scenefeed {

// One frame for the XeMFG backend, recorded on `list`.
struct XemfgFrame {
  ID3D12Resource* depth = nullptr;
  ID3D12Resource* motion = nullptr;
  uint32_t depth_state = 0, motion_state = 0;    // D3D12_RESOURCE_STATES
  uint32_t depth_x = 0, depth_y = 0, motion_x = 0, motion_y = 0;
  uint32_t width = 0, height = 0;                // the depth's part
  uint32_t motion_width = 0, motion_height = 0;  // the vectors' part
  float scale_x = 1.0f, scale_y = 1.0f;          // stored value x scale = pixels at the vectors' size, current to previous
  float jitter_x = 0.0f, jitter_y = 0.0f;
  float vertical_fov = 0.0f;                     // radians; 0 when unknown
  bool reversed = false;
  bool jittered_motion = false;
  bool reset = false;
};

// A FSR or XeSS upscaler call of a game that sl_host.hpp serves, before the upscaler runs.
struct UpscalerCall {
  const char* runtime = "";
  ID3D12GraphicsCommandList* list = nullptr;  // the game's, as the game passed it
  XemfgFrame frame;
  ID3D12Resource* output = nullptr;
  uint32_t output_state = 0;
};

// What the feed asks of the addon. Set once, before the first call.
struct Callbacks {
  void (*log)(const wchar_t* line) = nullptr;
  bool (*wanted)() = nullptr;  // "Add frame generation" is on for this process
  bool (*xemfg)() = nullptr;   // the XeMFG (CUDA) backend is active; otherwise DLSS-G, with either kind of kernels
  bool (*optiscaler)() = nullptr;
  bool (*xefg_is_ours)() = nullptr;  // MFG Unlock may load libxess_fg.dll itself (XeMFG, XeMFG DLSS-G)
  std::wstring (*streamline_folder)() = nullptr;     // without a trailing separator
  void (*interposer_loaded)(HMODULE module) = nullptr;  // before its slInit
  void (*before_chain)() = nullptr;                  // just before Streamline makes the swap chain
  void (*game_frame)() = nullptr;                    // each frame the game presents on the DLSS-G route
  // Swap chains made by ReShade so far whose format another addon changed under Streamline (RenoDX's HDR upgrade).
  uint64_t (*format_changes)() = nullptr;
  bool (*xemfg_tag)(ID3D12GraphicsCommandList* list, const XemfgFrame& frame, uint64_t& submission) = nullptr;
  void (*xemfg_cancel)(uint64_t submission) = nullptr;
  int (*xemfg_reversed)() = nullptr;  // the depth convention the XeMFG output was made with: 1 reversed, 0 not, -1 no output
  void (*upscaler_call)(const UpscalerCall& call) = nullptr;
  void (*before_vulkan_chain)() = nullptr;  // a Vulkan game is about to get its chain: hooks of the output's go in
  bool (*prepare_drs)() = nullptr;          // hook NvAPI_DRS_GetSetting (OnDrsRead); false when it could not go in
  void (*discover_ngx)() = nullptr;         // look for _nvngx.dll's DirectX 11 entry points (ngx11_hooks.hpp)
};
void Initialize(const Callbacks& callbacks) noexcept;
const Callbacks& callbacks() noexcept;
std::wstring SettingsFile();

// The feed serves this process (decided once, at the first call with the option on).
bool Wanted() noexcept;
// Why not ("" when it does): "switched_off", "anti_cheat", "game_inputs_on_disk" (DLSS in the game's folder), ...
const char* Refusal() noexcept;

// From ReShade's init_device. `device` may be wrapped or native; both calls return at once for devices of the feed's.
void OnDevice12(ID3D12Device* device) noexcept;
void OnDevice11() noexcept;
bool DlssgStarted() noexcept;  // MFG Unlock's own Streamline runs for the feed

// feed_vulkan.cpp, from ReShade's create_device before vkCreateInstance. True: the feed serves this Vulkan game (no
// other Vulkan route may start) and `version` is raised to 1.2 when the game asked for less.
bool BeginVulkan(uint32_t& version) noexcept;
bool VulkanServed() noexcept;

// NGX's DirectX 11 evaluation of the game's own DLSS, before it runs. `parameters`: NVSDK_NGX_Parameter.
void OnNgxEvaluate11(void* context, const void* parameters) noexcept;
// A NVAPI profile read (`setting`: NVDRS_SETTING_V1) after the driver answered: what the caller gets.
int OnDrsRead(uint32_t id, int result, void* setting, HMODULE caller) noexcept;

// ---- the XeMFG backend's own swap chain (xemfg/native_bridge.cpp, native_swapchain.cpp)
// A DirectX 11 game's swap chain through the DirectX 12 bridge. False: create it as before.
bool Create11(IDXGIFactory* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain** chain, HRESULT& result) noexcept;
// Whether the feed supplies the inputs of a chain created on this queue.
bool Feeds12(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc) noexcept;
bool XemfgArmed() noexcept;  // the feed serves this process and the backend is XeMFG
void BeforePresent(IDXGISwapChain* chain, IUnknown* queue, bool partial) noexcept;
void AfterPresent(IDXGISwapChain* chain, HRESULT result) noexcept;
bool Resizing(IDXGISwapChain* chain) noexcept;
void Resized(IDXGISwapChain* chain, HRESULT result) noexcept;
void ColorSpace(IDXGISwapChain* chain, DXGI_COLOR_SPACE_TYPE space) noexcept;
void Detach(IDXGISwapChain* chain) noexcept;

// ---- the panel and the support report
struct Status {
  bool wanted = false;
  const char* refusal = "";
  bool dlssg_seat = false;     // the DLSS-G route's swap chain is up
  bool xemfg_seat = false;
  bool bridged = false;        // a DirectX 11 game presented through DirectX 12
  bool feeding = false;        // depth reaches the generator (or would: generation_off)
  bool generation_off = false;  // the player's switch: DLSS or DLAA alone
  bool depth = false;
  const char* seat_why = "";   // why there is no generator
  const char* refusal_file = "";  // the file beside the game that keeps the feed off
  const char* start_why = "";  // the step the private Streamline's start failed at
  bool vulkan = false;         // `bridged` from a Vulkan game
  bool depth_empty = false;    // the game never writes to its depth: a 2D game
  uint32_t speed_fps = 0;      // the game's speed is right up to this frame rate (0: any)
  bool speed_held = false;     // and the feed holds it there
  const char* speed_mod = "";  // a mod that sees to it already
  const char* inputs = "";     // "FSR 3.1", "XeSS", ...; "" when found by watching the game draw
  int motion = 0;              // 0 none, 1 the game's, 2 the game's upscaler's, 3 the camera's, solved from the picture, 4 zero vectors
  char decoding[32]{};
  uint32_t width = 0, height = 0;
  uint64_t frames = 0;
  // DLSS Super Resolution / DLAA
  bool dlss_wanted = false, dlss_running = false, dlss_replaces_upscaler = false;
  const char* dlss_why = "";
  uint32_t render_width = 0, render_height = 0, output_width = 0, output_height = 0;
  bool game_sets_resolution = false;  // the size DLSS works at is the game's own upscaler setting
  bool engine_resolution = false;     // the feed can ask this game for a smaller size (Unity, Unreal, UE3, FromSoftware)
  const char* resolution_why = "";
  uint32_t shown = 0;          // frames DLSS-G showed for the last real one
};
Status Read() noexcept;
std::string Describe();

// Frames DLSS-G showed for the last real one (0: none yet).
void NotePresented(uint32_t presented) noexcept;

// Another DLSS preset was chosen: the feed sends its DLSS its options again.
void DlssPresetChanged() noexcept;

// feed_chain.cpp: the swap chains of the DLSS-G route.
bool InstallFactoryHooks() noexcept;
bool Fp16Refused() noexcept;
const char* ChainWhy() noexcept;  // why the last swap chain did not go through the feed
bool SeatChainUp() noexcept;

// The 64-bit helper of a 32-bit game (game32/link.h): serves the game until it ends. The handles are from the
// helper's command line.
int Serve32(HANDLE map, HANDLE ask, HANDLE answer, HANDLE game) noexcept;

}  // namespace mfgunlock::scenefeed
