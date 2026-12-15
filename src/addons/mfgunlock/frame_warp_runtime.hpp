// SPDX-License-Identifier: MIT
#pragma once
// 1.13.0 (Frame Warp): NVIDIA's Reflex 2 Frame Warp runtime (nvngx_latewarp.dll, NGX feature 15) on the frame the
// display is about to get.
//
// The runtime is hosted the way DLSS 5 hosts nvngx_dlssnr.dll (nr_runtime.hpp): loaded by MFG Unlock, called through
// mfgunlock_nvngx.dll (the snippet answers only callers whose module path contains "nvngx.dll") with a parameter
// block of MFG Unlock's own (nr_parameters.hpp). The game's NGX is never touched: no second Init of the driver's NGX
// core under someone else's application id. tests/latewarp_probe.cpp checks this route outside any game: a 2-degree
// turn moved the picture by 22.00 pixels where the turn predicts 21.77, and the 128-byte matrix buffer the card reads
// when it runs the warp wins over the matrices handed over when it is recorded.
//
// The file is the user's own: beside the add-on or the game, at [FrameWarp] RuntimePath, or in THE FINALS (which
// ships it) in a Steam library. It must carry NVIDIA's signature. Nothing is downloaded.
//
// Each warp, on a command list of MFG Unlock's own, on the queue that presents, before Present:
//   back buffer -> copy (the picture with the HUD) -> the runtime -> output -> back buffer.
// With the game's picture without the HUD and its HUD layer (colour and alpha), the runtime warps the scene under
// the HUD and leaves the HUD where it is: out = picture + (scene(warped from) - scene(here)) * (1 - hud.alpha(here)).
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include <include/reshade.hpp>

#include "frame_warp_math.hpp"
#include "nr_parameters.hpp"
#include "nr_runtime.hpp"

namespace mfgunlock::framewarp::runtime {

enum class State : int {
  kOff = 0,        // not looked for yet
  kNoRuntime,      // nvngx_latewarp.dll not found
  kUnsigned,       // found, without NVIDIA's signature
  kNoShim,         // mfgunlock_nvngx.dll could not be written or found
  kRefused,        // the runtime refused this GPU or driver
  kFailed,         // a call failed; not tried again this session
  kReady,          // ready to warp
};
inline const char* StateName(State s) {
  static const char* kNames[] = {"not started", "nvngx_latewarp.dll not found", "nvngx_latewarp.dll is not NVIDIA's",
                                 "mfgunlock_nvngx.dll missing", "refused by the runtime", "failed", "ready"};
  return kNames[static_cast<int>(s)];
}

// One warp's inputs. Every texture the runtime reads is in NON_PIXEL_SHADER_RESOURCE.
struct Inputs {
  ID3D12Resource* backbuffer = nullptr;  // in PRESENT before and after
  ID3D12Resource* depth = nullptr;
  uint32_t depth_w = 0, depth_h = 0;  // the part of the depth texture that holds the frame
  bool depth_inverted = false;
  ID3D12Resource* hudless = nullptr;  // optional, both or neither, the back buffer's size
  ID3D12Resource* ui = nullptr;
  // Without the game's HUD layer: its picture without the HUD for this frame (the back buffer's size). The HUD is
  // then where the back buffer differs from it (HudMask). On a generated frame, `last_hud` keeps the newest real
  // frame's HUD in place (generated frames carry that HUD).
  ID3D12Resource* scene = nullptr;
  bool last_hud = false;
  // With `last_hud`: the newest real frame's picture without the HUD, put under the HUD of the generated picture
  // (Compose), when XMX made no picture of its own without the HUD ([DLSSG] HudFix=0).
  ID3D12Resource* last_scene = nullptr;
  // With `last_hud`: the game's own HUD layer of the newest real frame (the back buffer's size), when it tags one:
  // kept exactly on the generated frame, rather than the HUD found from the pictures.
  ID3D12Resource* last_ui = nullptr;
  // The HUD must stay (the game tags its picture without it): no warp when it cannot be kept, rather than a frame
  // whose HUD jumps with the scene.
  bool hud_required = false;
  // What is nearer than this (metres, from the depth) stays where it is (Latewarp.NoWarpMask): the first-person
  // weapon and hands turn with the camera, so the warp would move them and the next real frame put them back.
  float hold_near_m = 0;
  // [FrameWarp] HoldGrowPx: what is held, grown by that many pixels around.
  uint32_t hold_grow_px = 0;
  // 1.13.0, [FrameWarp] HoldMoving: what moves with the camera is held too (the weapon, the player in third person,
  // a sight's glow): the game's motion vectors of the depth's frame (`mvec`, its size, Streamline's mvecScale and
  // cameraMotionIncluded) against the camera's own motion there (its clipToPrevClip), nearer than `hold_reach`
  // (the units of the hold's distance). Null `mvec`: not looked for.
  ID3D12Resource* mvec = nullptr;
  uint32_t mvec_w = 0, mvec_h = 0;
  float mvec_scale[2]{};
  bool camera_motion_included = true;
  math::Mat4 clip_to_prev{};
  float hold_reach = 0;
  // What moved with the camera is remembered, the memory times this a present (0 forgets it, 1 keeps it).
  float memory_decay = 0;
  // 1.13.0, HoldMoving by colour: the depth's frame's picture without the HUD and the one before's (the back
  // buffer's size). What stays put on the screen while the scene behind it moves with the camera is held too: a
  // sight's glow drawn without depth or motion (Cyberpunk 2077, 2026-12-15), near what is held. Both or neither.
  ID3D12Resource *colour_now = nullptr, *colour_was = nullptr;
  // 1.13.0, [FrameWarp] Background: the scene behind what is held, kept from the frames before. `bg_scene` is the
  // depth's frame's picture without the HUD (the back buffer's size), `bg_frame` its id, `clip_to_prev` its
  // clipToPrevClip. On a generated frame the depth's frame is the newer one (EdgeFix's to_newer); else the frame
  // drawn. Null `bg_scene`: not kept, not used.
  ID3D12Resource* bg_scene = nullptr;
  uint32_t bg_frame = 0;
  bool bg_is_newer = false;
  // The real frame before's depth, on a generated frame: its weapon lies between the two frames' places.
  ID3D12Resource* depth_before = nullptr;
  // [FrameWarp] Debug: what is held tinted green, the HUD found magenta, on the warped picture.
  bool debug = false;
  math::Mat4 drawn_view{}, drawn_proj{}, target_view{}, target_proj{};
  // A newer frame's picture without the HUD (the back buffer's size) and its camera: on a generated frame, the real
  // frame it leads up to, drawn nearer the camera the warp turns to. What the turn brings in past the picture's
  // edges is taken from it (EdgeFix).
  ID3D12Resource* newer = nullptr;
  math::Mat4 newer_view{}, newer_proj{};
  // 1.13.0: the older real frame's picture without the HUD and its camera (on a real frame, the one before; on a
  // generated one, the real frame it leads away from), for a turn that stops or comes back; the two frames' depths,
  // for the holes behind what is near (EdgeFix). [FrameWarp] Holes.
  ID3D12Resource* older = nullptr;
  math::Mat4 older_view{}, older_proj{};
  ID3D12Resource *newer_depth = nullptr, *older_depth = nullptr;
  bool fill_holes = true;
  // With hold_near_m: what is near (the weapon) is not held by the runtime (Latewarp.NoWarpMask, which made up the
  // scene beside it, a smear) but laid over the warped picture as the HUD is, from the picture drawn, and taken out
  // of the picture warped, the scene behind it from the newer frame or the scene around it (Layer).
  bool viewmodel_layer = false;
};

class Host {
 public:
  // Once: where the runtime and the shim are. `addon_dir` is MFG Unlock's folder.
  State Locate(const std::filesystem::path& addon_dir, const std::wstring& configured) {
    std::lock_guard guard(lock_);
    if (state_ != State::kOff) return state_;
    std::vector<std::filesystem::path> candidates;
    if (!configured.empty()) {
      std::filesystem::path c(configured);
      candidates.push_back(std::filesystem::is_directory(c) ? c / L"nvngx_latewarp.dll" : c);
    }
    candidates.push_back(addon_dir / L"nvngx_latewarp.dll");
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    candidates.push_back(std::filesystem::path(exe).parent_path() / L"nvngx_latewarp.dll");
    for (const auto& finals : FinalsCopies()) candidates.push_back(finals);
    std::error_code error;
    for (const auto& c : candidates)
      if (!c.empty() && std::filesystem::is_regular_file(c, error)) {
        path_ = c.wstring();
        break;
      }
    if (path_.empty()) return Set(State::kNoRuntime, "nvngx_latewarp.dll was not found beside the add-on or the game, "
                                                     "at [FrameWarp] RuntimePath, or in THE FINALS.");
    version_ = mfgunlock::nr::internal::Runtime::FileVersion(path_);
    char text[MAX_PATH + 96];
    std::snprintf(text, sizeof(text), "runtime %ls, version %s", path_.c_str(), version_.empty() ? "unknown" : version_.c_str());
    Log(text);
    if (!mfgunlock::nr::internal::SignedByNvidia(path_)) return Set(State::kUnsigned, "it does not carry NVIDIA's signature; not loaded.");
    shim_ = mfgunlock::nr::internal::Runtime::ExtractShim();
    if (shim_.empty()) {
      const auto beside = addon_dir / L"MFGUnlock-DLSS5" / L"mfgunlock_nvngx.dll";
      if (std::filesystem::exists(beside, error)) shim_ = beside.wstring();
    }
    if (shim_.empty()) return Set(State::kNoShim, "mfgunlock_nvngx.dll could not be written or found.");
    located_ = true;
    return state_ = State::kOff;
  }

  State state() const { return state_; }
  bool located() const { return located_; }
  const std::wstring& path() const { return path_; }
  const std::string& version() const { return version_; }
  const std::string& why() const { return why_; }
  uint64_t warps() const { return warps_.load(std::memory_order_relaxed); }

  // Records the warp of `in.backbuffer` and submits it on `queue`, ahead of the present. False when nothing was
  // submitted (the frame goes out as it is). Never waits for the GPU: a frame whose slot is still in use is left.
  bool Warp(ID3D12CommandQueue* queue, const Inputs& given) {
    Inputs in = given;  // its depth may be swapped for one turned into R32_FLOAT (DepthAsFloat)
    if (queue == nullptr || in.backbuffer == nullptr || in.depth == nullptr) return false;
    std::lock_guard guard(lock_);
    if (!located_ || state_ == State::kUnsigned || state_ == State::kNoShim || state_ == State::kRefused ||
        state_ == State::kFailed || state_ == State::kNoRuntime)
      return false;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) return false;
    Step("start");
    if (state_ == State::kOff && !Start(device.Get())) return false;
    if (device.Get() != device_.Get()) return false;  // another device than the one the runtime was started on
    Step("back buffer description");
    const D3D12_RESOURCE_DESC bd = in.backbuffer->GetDesc();
    Step("pictures");
    if (!Pictures(bd)) return false;
    const uint32_t slot_index = static_cast<uint32_t>(next_ % kSlots);
    Slot& slot = slots_[slot_index];
    // Frame generation hands over four frames at once: with four slots one in fifty still found its slot's last
    // warp unfinished and went out unwarped, a step back in a quick turn (2026-12-14). Eight, and a short wait.
    if (fence_->GetCompletedValue() < slot.done) {
      HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (event != nullptr && SUCCEEDED(fence_->SetEventOnCompletion(slot.done, event))) WaitForSingleObject(event, 3);
      if (event != nullptr) CloseHandle(event);
      if (fence_->GetCompletedValue() < slot.done) {
        busy_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
    }
    if (slot.masked) {
      slot.masked = false;
      Measure(slot_index);
    }
    if (slot.held) {
      slot.held = false;
      if (mask_counts_ != nullptr && hold_samples_ != 0)
        held_permille_.store(static_cast<uint32_t>(1000.0 * mask_counts_[kSlots + slot_index] / double(hold_samples_)),
                             std::memory_order_relaxed);
    }
    Step("command list reset");
    if (FAILED(slot.allocator->Reset()) || FAILED(list_->Reset(slot.allocator.Get(), nullptr))) return Fail("command list reset");
    ID3D12GraphicsCommandList* l = list_.Get();
    // A depth of 24 bits with stencil comes as its bits (R32_UINT): into R32_FLOAT first.
    if (in.depth->GetDesc().Format == DXGI_FORMAT_R32_UINT) {
      if (!DepthAsFloat(l, in.depth, slot_index)) {
        l->Close();
        return false;
      }
      if (in.newer_depth == in.depth) in.newer_depth = depth_float_.Get();
      in.depth = depth_float_.Get();
      in.depth_before = nullptr;
      in.older_depth = nullptr;  // its bits, not a depth: no holes from it
    }
    // The feature, for this size.
    if (!feature_ || width_ != bd.Width || height_ != bd.Height) {
      if (feature_) {
        WaitIdle(queue);
        ReleaseFeature();
      }
      P()->Set("Latewarp.Output.Width", static_cast<unsigned>(bd.Width));
      P()->Set("Latewarp.Output.Height", static_cast<unsigned>(bd.Height));
      P()->Set("CreationNodeMask", 1u);
      P()->Set("VisibilityNodeMask", 1u);
      Step("CreateFeature");
      const int r = create_(create_fn_, l, kFeature, &params_, reinterpret_cast<void**>(&feature_));
      if (r != 1 || feature_ == nullptr) {
        feature_ = nullptr;
        l->Close();
        return Fail(("CreateFeature 0x" + Hex(r)).c_str());
      }
      width_ = static_cast<uint32_t>(bd.Width);
      height_ = bd.Height;
      char text[96];
      std::snprintf(text, sizeof(text), "NVIDIA's feature (NGX 15) created for %ux%u.", width_, height_);
      Log(text);
    }
    // The picture as it is, read by the runtime.
    Step("copy of the back buffer");
    Barrier(l, in.backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(l, colour_.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(colour_.Get(), in.backbuffer);
    Barrier(l, colour_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
    // The two cameras, also where the card reads them when it runs the warp.
    float buffer[32];
    if (!math::MatrixBuffer(in.target_view.data(), in.target_proj.data(), in.drawn_view.data(), in.drawn_proj.data(), buffer)) {
      l->Close();
      return false;
    }
    std::memcpy(slot.mapped, buffer, sizeof(buffer));
    std::memcpy(mats_[0], in.target_view.data(), 64);
    std::memcpy(mats_[1], in.target_proj.data(), 64);
    std::memcpy(mats_[2], in.drawn_view.data(), 64);
    std::memcpy(mats_[3], in.drawn_proj.data(), 64);
    // The HUD: the game's layers; else one found from its picture without the HUD; else, on a generated frame, the
    // newest one found (over the generated picture itself, which carries that HUD).
    ID3D12Resource *hudless = nullptr, *ui = nullptr;
    const uint64_t now = GetTickCount64();
    if (in.hudless != nullptr && in.ui != nullptr) {
      hudless = in.hudless;
      ui = in.ui;
      // Found from them as well, for the generated frames after it: they have only the newest HUD found to keep, and
      // with the game's layers none was ever found (RESIDENT EVIL requiem, 2026-12-14: every generated frame went out
      // unwarped, three in four).
      if (HudMask(l, in.hudless, slot_index)) {
        slot.masked = true;
        mask_tick_ = now;
      }
    } else if (in.scene != nullptr && HudMask(l, in.scene, slot_index)) {
      slot.masked = true;
      mask_tick_ = now;
      hudless = in.scene;
      ui = ui_.Get();
      found_.fetch_add(1, std::memory_order_relaxed);
    } else if (in.last_hud && in.last_ui != nullptr && MaskReady()) {
      // The game's own HUD layer, the newest real frame's: the HUD kept exactly, the newest real frame's scene under it.
      hudless = in.last_scene != nullptr && Compose(l, in.last_scene, slot_index, in.last_ui) ? scene_.Get() : colour_.Get();
      ui = in.last_ui;
      reused_.fetch_add(1, std::memory_order_relaxed);
    } else if ((in.last_hud || in.last_scene != nullptr) && ui_ && mask_tick_ != 0 && now - mask_tick_ < 3000 &&
               !mask_off_) {
      // (A HUD stands still: the newest one found, even a few seconds old, beats one moved with the scene.)
      // Under the HUD, the newest real frame's scene: the warp then pulls no copy of the HUD out from under it.
      hudless = in.last_scene != nullptr && Compose(l, in.last_scene, slot_index) ? scene_.Get() : colour_.Get();
      ui = ui_.Get();
      reused_.fetch_add(1, std::memory_order_relaxed);
    }
    bool hud = hudless != nullptr && ui != nullptr;
    if (!hud && in.hud_required && !mask_off_) {
      l->Close();
      no_hud_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    // What is near stays: the weapon in the hands.
    const bool held = in.hold_near_m > 0 && Hold(l, in, slot_index);
    if (held) slot.held = true;
    // The weapon as a layer over the warp, rather than held by the runtime.
    const bool layered = held && in.viewmodel_layer && Layer(l, in, hud ? hudless : colour_.Get(), hud ? ui : nullptr, slot_index);
    if (layered) {
      hudless = layer_scene_.Get();
      ui = layer_ui_.Get();
      hud = true;
    }
    // The scene behind what is held, kept from the frames before (EdgeFix shows it where the turn brings it out).
    bg_ready_ = held && !layered && KeepBackground(l, in, slot_index);
    P()->Set("Latewarp.NoWarpMask", held && !layered ? nowarp_.Get() : static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Latewarp.HudlessColor", hud ? hudless : colour_.Get());
    P()->Set("Latewarp.Backbuffer", hud ? colour_.Get() : static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Latewarp.UIColorAlpha", hud ? ui : static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Depth", in.depth);
    P()->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
    P()->Set("Output", output_.Get());
    for (const char* key : {"Latewarp.HudlessColor", "Latewarp.Output", "Latewarp.Backbuffer", "Latewarp.UIColorAlpha"})
      Subrect(key, width_, height_);
    Subrect("Latewarp.Depth", in.depth_w ? in.depth_w : width_, in.depth_h ? in.depth_h : height_);
    Subrect("Latewarp.NoWarpMask", held && !layered ? width_ : 0, held && !layered ? height_ : 0);
    P()->Set("Latewarp.MatrixBuffer", static_cast<void*>(slot.matrices.Get()));
    P()->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(mats_[0]));
    P()->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(mats_[1]));
    P()->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(mats_[2]));
    P()->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(mats_[3]));
    P()->Set("Latewarp.DepthInverted", in.depth_inverted ? 1u : 0u);
    P()->Set("Latewarp.EvalFlags", 0u);
    P()->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    P()->Set("Latewarp.IsRenderedFrame", 0u);
    P()->Set("Latewarp.FrameID", ++frame_id_);
    Step("EvaluateFeature");
    const int r = evaluate_(evaluate_fn_, l, feature_, &params_, nullptr);
    if (r != 1) {
      l->Close();
      // A platform error: in Cyberpunk 2077 (2026-12-13) NVIDIA's runtime logged "NvAPI_D3D12_LaunchCubinShader
      // failed" (to the game's sl.log), where the same calls in tests/latewarp_probe.cpp work. The driver's NGX is
      // no way around it: its core (1.4.0 with driver 621.1) refuses this runtime (Init OutOfDate from the
      // runtime's folder; CreateFeature UnableToInitializeFeature from the game's).
      ReleaseFeature();
      return Fail(r == kPlatformError ? "EvaluateFeature 0xBAD00002: NVIDIA's runtime could not launch its shaders "
                                        "(NvAPI_D3D12_LaunchCubinShader; the game's sl.log has its log)"
                                      : ("EvaluateFeature 0x" + Hex(r)).c_str());
    }
    EdgeFix(l, in, hud ? hudless : colour_.Get(), hud ? ui : nullptr, buffer, slot_index);
    if (in.debug) Tint(l, held, hud && ui == ui_.Get(), slot_index);
    // The warped picture back in place.
    Step("copy back to the back buffer");
    Barrier(l, output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(l, in.backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(in.backbuffer, output_.Get());
    Barrier(l, in.backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    Barrier(l, output_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (FAILED(l->Close())) return Fail("command list close");
    ID3D12CommandList* lists[] = {l};
    Step("ExecuteCommandLists");
    queue->ExecuteCommandLists(1, lists);
    slot.done = ++fence_value_;
    queue->Signal(fence_.Get(), slot.done);
    ++next_;
    warps_.fetch_add(1, std::memory_order_relaxed);
    Step("");
    return true;
  }

  // Where the last warp was (for a fault inside one: addon_framewarp.inl's guard).
  const char* step() const { return step_.load(std::memory_order_relaxed); }
  // A fault inside Warp: off for the session. No lock: the faulting call may still hold it.
  void Crashed(unsigned long code) {
    char text[160];
    std::snprintf(text, sizeof(text), "a fault (0x%08lX) during \"%s\"; Frame Warp is off for this session.", code, step());
    state_ = State::kFailed;
    why_ = text;
    reshade::log::message(reshade::log::level::error, (std::string("mfgunlock: Frame Warp: ") + text).c_str());
  }
  bool crashed() const { return state_ == State::kFailed && why_.rfind("a fault", 0) == 0; }

  uint64_t busy() const { return busy_.load(std::memory_order_relaxed); }
  uint64_t edges_newer() const { return edges_newer_.load(std::memory_order_relaxed); }
  uint64_t edges_older() const { return edges_older_.load(std::memory_order_relaxed); }
  uint64_t holes() const { return holes_.load(std::memory_order_relaxed); }
  uint64_t layered() const { return layered_.load(std::memory_order_relaxed); }
  // 1.13.0: warps that looked for what stays on the screen by colour, and that showed the scene kept behind what is held.
  uint64_t by_colour() const { return by_colour_.load(std::memory_order_relaxed); }
  uint64_t background() const { return bg_used_.load(std::memory_order_relaxed); }
  // The HUD found from the game's picture without it: warps that found it, warps that kept the newest one (generated
  // frames), and the share of the picture it covered last (per mille).
  uint64_t hud_found() const { return found_.load(std::memory_order_relaxed); }
  uint64_t hud_reused() const { return reused_.load(std::memory_order_relaxed); }
  // Of the picture, what the last hold kept in place (per mille); warps left out for want of the HUD.
  uint32_t held_permille() const { return held_permille_.load(std::memory_order_relaxed); }
  uint64_t no_hud() const { return no_hud_.load(std::memory_order_relaxed); }
  uint64_t hud_composed() const { return composed_.load(std::memory_order_relaxed); }
  uint32_t hud_share_permille() const { return share_permille_.load(std::memory_order_relaxed); }

  // Before the game's Streamline shuts down, or its device goes: the feature released, the runtime shut down and
  // unloaded while the log sinks it was given still exist. Frame Warp stays off afterwards.
  void Shutdown(ID3D12CommandQueue* queue) {
    std::lock_guard guard(lock_);
    if (feature_ != nullptr) {
      WaitIdle(queue);
      ReleaseFeature();
    }
    colour_.Reset();
    output_.Reset();
    ui_.Reset();
    scene_.Reset();
    nowarp_.Reset();
    memory_.Reset();
    ResetBackground();
    mask_tick_ = 0;
    picture_ = {};
    if (snippet_ != nullptr) {
      if (shutdown_device_ != nullptr && shutdown1_fn_ != nullptr && device_) shutdown_device_(shutdown1_fn_, device_.Get());
      FreeLibrary(snippet_);
      snippet_ = nullptr;
      Log("NVIDIA's runtime shut down and unloaded, before the game's Streamline.");
    }
    if (located_ && state_ != State::kFailed) {
      state_ = State::kFailed;
      why_ = "the game's Streamline shut down";
    }
  }

  // Before the device or the swap chain goes: the GPU is waited for, the feature released.
  void Release(ID3D12CommandQueue* queue) {
    std::lock_guard guard(lock_);
    if (feature_ != nullptr) {
      WaitIdle(queue);
      ReleaseFeature();
    }
    colour_.Reset();
    output_.Reset();
    ui_.Reset();
    scene_.Reset();
    nowarp_.Reset();
    memory_.Reset();
    ResetBackground();
    mask_tick_ = 0;
    picture_ = {};
    width_ = height_ = 0;
  }

  // The names the runtime asked for, for the support report.
  std::string Asked() const {
    std::string text;
    for (const auto& [name, found] : params_.Asked())
      if (!found) text += (text.empty() ? "" : ", ") + name;
    return text;
  }

 private:
  static constexpr int kFeature = 15, kSnippetSdk = 0x15, kSlots = 8, kPlatformError = int(0xBAD00002);

  static constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  using ShimInit = int(__cdecl*)(void*, unsigned long long, const wchar_t*, void*, int, const void*);
  using ShimCreate = int(__cdecl*)(void*, void*, int, void*, void**);
  using ShimEvaluate = int(__cdecl*)(void*, void*, const void*, const void*, void*);
  using ShimRelease = int(__cdecl*)(void*, void*);
  using ShimShutdownDevice = int(__cdecl*)(void*, void*);
  struct Slot {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12Resource> matrices;  // 256 bytes, upload heap, mapped for good
    float* mapped = nullptr;
    uint64_t done = 0;
    bool masked = false;  // its list found the HUD; its count is read when the slot comes round again
    bool held = false;    // its list held what is near; likewise
  };

  // ---- The HUD from the game's picture without it: a pixel is HUD where the back buffer differs from that picture
  // (one pixel of dilation for glyph edges), as xmx_hud_composite.hpp finds it for XMX. One pixel in 16 is counted:
  // a picture "without the HUD" that does not match the back buffer (effects after it) would make all of it HUD.
  static constexpr char kMaskShader[] = R"(
Texture2D<float4> Real : register(t0);
Texture2D<float4> Hudless : register(t1);
RWTexture2D<float4> Ui : register(u0);
RWByteAddressBuffer Count : register(u1);
RWTexture2D<float> History : register(u2);
cbuffer Params : register(b0) { uint2 size; float tolerance; uint slot; };
bool Hud(int2 p) {
  const float3 d = abs(Real[p].rgb - Hudless[p].rgb);
  return max(d.r, max(d.g, d.b)) > tolerance;
}
// The HUD pixel itself at alpha 1, the pixel of dilation around it at 0.5 (a soft edge rather than a ring of the
// unturned scene), and what was HUD a real frame ago at half its alpha (a glyph that flickers, or a HUD that fades,
// stays for one frame rather than coming and going).
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const bool centre = Hud(int2(id.xy));
  bool hud = centre;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
      hud = hud || Hud(clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(size) - 1));
  if (hud && (id.x & 3) == 0 && (id.y & 3) == 0) Count.InterlockedAdd(slot * 4, 1);
  float a = centre ? 1.0 : (hud ? 0.5 : 0.0);
  a = max(a, History[id.xy] * 0.5);
  if (a < 0.2) a = 0;
  History[id.xy] = a;
  Ui[id.xy] = a > 0 ? float4(Real[id.xy].rgb, a) : float4(0, 0, 0, 0);
}
)";
  // A generated picture with the newest real frame's scene under its HUD (the HUD found on that frame).
  static constexpr char kComposeShader[] = R"(
Texture2D<float4> Real : register(t0);
Texture2D<float4> Scene : register(t1);
Texture2D<float4> Ui : register(t2);
RWTexture2D<float4> Out : register(u0);
cbuffer Params : register(b0) { uint2 size; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  Out[id.xy] = Ui[id.xy].a > 0.5 ? float4(Scene[id.xy].rgb, 1) : Real[id.xy];
}
)";
  // The picture's edges after the warp. Where the turn shows what the picture never held, NVIDIA's runtime puts the
  // picture's own pixel from that place, unturned (tests/latewarp_probe.cpp --history: off by the whole turn, with or
  // without IsRenderedFrame, FrameID, motion vectors, EvalFlags, or a picture wider than its subrect): a seam with
  // the scene repeated beside it (Cyberpunk 2077, 2026-12-14). Instead: from a newer frame's picture when it holds
  // that place (bit 1), else the picture's nearest edge drawn out. The HUD (alpha over 0.5) stays.
  // The edges and the holes (EdgeFix). Each pixel of the warped picture is followed back at the far plane to the
  // picture drawn: outside it, the warp had nothing to show there (a strip at the screen's edge), and it is taken from
  // the newer frame (bit 1) or the older one (bit 4, 1.13.0: a turn that stops or comes back opens the strip on the
  // side the camera came from) where either shows it, else the picture's own edge.
  // Inside it (bit 8, 1.13.0): a hole behind something near, which the camera's moving uncovered (a third-person
  // camera circles the player: a halo around her, RESIDENT EVIL requiem, 2026-12-15). The depth the pixel shows is
  // looked for: followed back with a depth, then with the depth found there, a few times. A pixel that settles shows
  // what was drawn; one that swings between a near and a far depth shows what the near thing hid. That background is
  // then taken from the newer or older frame where its depth says it is in sight (bits 16 and 32: their depths).
  static constexpr char kEdgeShader[] = R"(
Texture2D<float4> Source : register(t0);
Texture2D<float4> Newer : register(t1);
Texture2D<float4> Ui : register(t2);
Texture2D<float4> Older : register(t3);
Texture2D<float> Depth : register(t4);
Texture2D<float> NewerDepth : register(t5);
Texture2D<float> OlderDepth : register(t6);
Texture2D<float> Held : register(t7);
Texture2D<float4> BgColour : register(t8);
Texture2D<float> BgDepth : register(t9);
RWTexture2D<float4> Out : register(u0);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) {
  row_major float4x4 to_drawn;
  row_major float4x4 to_newer;
  row_major float4x4 to_older;
  uint2 size;
  uint2 depth_size;
  float far_z;
  uint flags;
  float hold;  // HoldNearCm in metres: what is nearer stays in place, 0 none
  float4 lin;  // the projection's [10], [11], [14], [15]: a depth's distance
};
float2 Uv(float4x4 m, float4 c, out bool inside, out float z) {
  const float4 p = mul(c, m);
  const float3 n = p.xyz / p.w;
  const float2 uv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
  const float2 margin = 0.5 / float2(size);
  inside = p.w > 0 && all(uv >= margin) && all(uv <= 1 - margin);
  z = n.z;
  return uv;
}
float DepthAt(Texture2D<float> t, float2 uv) {
  const int2 q = clamp(int2(uv * float2(depth_size)), int2(0, 0), int2(depth_size) - 1);
  return t.Load(int3(q, 0));
}
float Dist(float d) { return min(abs((lin.z - d * lin.w) / (d * lin.y - lin.x)), 1e6); }
bool Same(float a, float b) {
  const float da = Dist(a), db = Dist(b);
  return abs(da - db) <= 0.04 * max(da, db);
}
// Debug (bit 64): what this pass wrote, tinted: the edge strip orange, a hole from the newer frame blue, from the older
// one cyan.
void Put(uint2 at, float3 c, float3 tint) {
  Out[at] = float4((flags & 64) != 0 ? lerp(c, tint, 0.6) : c, 1);
}
int2 Texel(float2 uv) { return clamp(int2(uv * float2(size)), int2(0, 0), int2(size) - 1); }
// [FrameWarp] Background (bit 128): the scene kept behind what is held (the depth's frame's place: the newer frame's,
// bit 256, else the frame drawn's), where the frame drawn had something held over it: the runtime had no scene there.
// Followed with the depth kept, as the holes are. Debug: yellow.
bool Background(uint2 at, float2 ndc) {
  const float4x4 to_bg = (flags & 256) != 0 ? to_newer : to_drawn;
  bool inside, shown;
  float z;
  // Not over what is near in the picture drawn, followed with its own depth: the weapon's pixels the mask missed
  // (thin parts, between two real frames' places) were painted over with the scene kept, and the weapon went
  // invisible (Cyberpunk 2077, 2026-12-15).
  if (hold > 0) {
    float own = DepthAt(Depth, Uv(to_drawn, float4(ndc, far_z, 1), shown, z));
    [unroll] for (int i = 0; i < 3; ++i) own = DepthAt(Depth, Uv(to_drawn, float4(ndc, own, 1), shown, z));
    if (Dist(own) < 1.5 * hold) return false;
  }
  float2 b = Uv(to_bg, float4(ndc, far_z, 1), inside, z);
  float d = BgDepth[Texel(b)];
  [unroll] for (int i = 0; i < 3; ++i) {
    if (!(d >= 0) || !inside) return false;
    b = Uv(to_bg, float4(ndc, d, 1), inside, z);
    d = BgDepth[Texel(b)];
  }
  if (!(d >= 0) || !inside) return false;
  const float2 drawn = Uv(to_drawn, float4(ndc, d, 1), shown, z);
  if (!shown || Held[Texel(drawn)] < 0.5) return false;
  Put(at, BgColour[Texel(b)].rgb, float3(1, 1, 0));
  return true;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  if ((flags & 2) != 0 && Ui[id.xy].a > 0.5) return;
  const float2 uv = (float2(id.xy) + 0.5) / float2(size);
  const float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
  bool inside, shown;
  float z;
  const float2 drawn = Uv(to_drawn, float4(ndc, far_z, 1), inside, z);
  if (!inside) {
    if ((flags & 1) != 0) {
      const float2 p = Uv(to_newer, float4(ndc, far_z, 1), shown, z);
      if (shown) {
        Put(id.xy, Newer.SampleLevel(Linear, p, 0).rgb, float3(1, 0.5, 0));
        return;
      }
    }
    if ((flags & 4) != 0) {
      const float2 p = Uv(to_older, float4(ndc, far_z, 1), shown, z);
      if (shown) {
        Put(id.xy, Older.SampleLevel(Linear, p, 0).rgb, float3(1, 0.5, 0));
        return;
      }
    }
    Put(id.xy, Source.SampleLevel(Linear, saturate(drawn), 0).rgb, float3(1, 0.5, 0));
    return;
  }
  // What is held stays where it is: its own pixels are the picture drawn's.
  if ((flags & 128) != 0 && Held[id.xy] < 0.5 && Background(id.xy, ndc)) return;
  if ((flags & 8) == 0) return;
  // (The nearest depth of the 3x3 around each pixel, tried 2026-12-15, made thin things such as a stair's rails as
  // wide as holes: their background was stretched over, RESIDENT EVIL requiem.)
  float d = DepthAt(Depth, drawn);
  [unroll] for (int i = 0; i < 3; ++i) d = DepthAt(Depth, Uv(to_drawn, float4(ndc, d, 1), shown, z));
  const float d2 = DepthAt(Depth, Uv(to_drawn, float4(ndc, d, 1), shown, z));
  if (Same(d, d2)) return;
  const bool first_far = Dist(d) > Dist(d2);
  const float back = first_far ? d : d2, front = first_far ? d2 : d;
  if (Dist(back) < 1.3 * Dist(front)) return;
  // A near thing held in place (HoldNearCm) opens no hole where the warp alone would: it did not move. Filled
  // anyway, the arm beside the held hand came out as a stretched copy of it (RESIDENT EVIL requiem, Debug, 2026-12-15).
  if (hold > 0 && Dist(front) < hold) return;
  if ((flags & 1) != 0) {
    const float2 p = Uv(to_newer, float4(ndc, back, 1), shown, z);
    if (shown && ((flags & 16) == 0 || Same(DepthAt(NewerDepth, p), z))) {
      Put(id.xy, Newer.SampleLevel(Linear, p, 0).rgb, float3(0, 0.3, 1));
      return;
    }
  }
  if ((flags & 4) != 0 && (flags & 32) != 0) {
    const float2 p = Uv(to_older, float4(ndc, back, 1), shown, z);
    if (shown && Same(DepthAt(OlderDepth, p), z)) Put(id.xy, Older.SampleLevel(Linear, p, 0).rgb, float3(0, 1, 1));
  }
  // (A hole in no frame filled with the background beside it, stretched, tried 2026-12-15: it also stretched over
  // the rails of a stair, and the halo stayed. Left to NVIDIA's runtime.)
}
)";
  // The weapon as a layer: where Held (Hold's mask) is set, the picture drawn goes into the layer laid over the warp
  // (the HUD's, which wins where it has alpha), and the picture to warp gets the scene behind the weapon: from the
  // newer frame (bit 1) where that frame shows it (its weapon is where this one's is: the mask says), else the mean
  // of the nearest scene in eight directions.
  static constexpr char kLayerShader[] = R"(
Texture2D<float4> Scene : register(t0);
Texture2D<float4> Real : register(t1);
Texture2D<float> Held : register(t2);
Texture2D<float4> Ui : register(t3);
Texture2D<float4> Newer : register(t4);
RWTexture2D<float4> OutScene : register(u0);
RWTexture2D<float4> OutUi : register(u1);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) { row_major float4x4 to_newer; uint2 size; float far_z; uint flags; };
bool Inside(int2 p) { return all(p >= 0) && all(p < int2(size)); }
static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
// Held within r pixels: the mask is cut at 0.5 from a depth smaller than the picture, and the weapon's own edge lies
// just outside it. Left in the scene that edge turned with it, a copy of the weapon's outline beside it (2026-12-14).
bool HeldNear(int2 p, int r) {
  if (Held[p] >= 0.5) return true;
  [unroll] for (int i = 0; i < 8; ++i) {
    const int2 a = p + kDirs[i] * r, b = p + kDirs[i] * (r / 2);
    if ((Inside(a) && Held[a] >= 0.5) || (Inside(b) && Held[b] >= 0.5)) return true;
  }
  return false;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const int2 p = int2(id.xy);
  const float4 ui = (flags & 2) != 0 ? Ui[p] : float4(0, 0, 0, 0);
  const bool held = Held[p] >= 0.5;
  if (!held && !HeldNear(p, 24)) {
    OutScene[p] = Scene[p];
    OutUi[p] = ui;
    return;
  }
  // Laid over unmoved: the weapon itself. The scene under it and its edge is made up, so nothing of it turns.
  OutUi[p] = !held ? ui : (ui.a > 0.5 ? ui : float4(Real[p].rgb, 1));
  if ((flags & 1) != 0) {
    const float2 uv = (float2(p) + 0.5) / float2(size);
    const float4 c = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, far_z, 1), to_newer);
    if (c.w > 0) {
      const float2 n = c.xy / c.w;
      const float2 nuv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
      const int2 q = int2(nuv * float2(size));
      // Wide of the weapon: in the next real frame it sways elsewhere with the turn, and taken from there it showed
      // a second weapon.
      if (all(nuv >= 0) && all(nuv <= 1) && Inside(q) && !HeldNear(q, 64)) {
        OutScene[p] = float4(Newer.SampleLevel(Linear, nuv, 0).rgb, 1);
        return;
      }
    }
  }
  float3 sum = 0;
  float found = 0;
  [unroll] for (int i = 0; i < 8; ++i) {
    [loop] for (int step = 16; step <= 512; step *= 2) {
      const int2 q = p + kDirs[i] * step;
      if (!Inside(q)) break;
      if (!HeldNear(q, 24)) {
        sum += Scene[q].rgb;
        found += 1;
        break;
      }
    }
  }
  OutScene[p] = found > 0 ? float4(sum / found, 1) : Scene[p];
}
)";
  // A depth of 24 bits with stencil (D24_UNORM_S8_UINT), copied as its bits: the depth is the low 24.
  static constexpr char kDepthShader[] = R"(
Texture2D<uint> Bits : register(t0);
RWTexture2D<float> Depth : register(u0);
cbuffer Params : register(b0) { uint2 size; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  Depth[id.xy] = float(Bits[id.xy] & 0xFFFFFF) / 16777215.0;
}
)";
  // What is near (the first-person weapon): 1 where the depth, 5x5 around (the thin sights of a generated frame's
  // weapon, between two real frames' places), says nearer than `limit` metres.
  // Depth to view distance from the projection (row vectors): z = P[14] / (P[11] * depth - P[10]).
  static constexpr char kHoldShader[] = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float> Before : register(t1);
Texture2D<float2> Motion : register(t2);
RWTexture2D<float> Mask : register(u0);
RWByteAddressBuffer Count : register(u1);
RWTexture2D<float> Memory : register(u2);
Texture2D<float4> Now : register(t3);
Texture2D<float4> Was : register(t4);
cbuffer Params : register(b0) {
  uint2 size; uint2 depth_size;
  float a; float b; float c; float limit;
  uint slot; uint grow; uint moving; uint camera_included;  // moving: 1 by the motion vectors, 2 by colour
  float2 mv_scale; uint2 mv_size;
  float reach; float min_uv; float decay; uint remember;
  row_major float4x4 to_prev;
};
float DistanceAt(float d) {
  const float den = c * d - a;
  return abs(den) > 1e-12 ? abs(b / den) : 1e30;
}
bool NearAt(float d) { return DistanceAt(d) < limit; }
// Where the camera's own motion takes the scene at `uv` with depth `d`, in UV (its clipToPrevClip); false behind it.
bool CameraMotion(float2 uv, float d, out float2 cam) {
  const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), to_prev);
  cam = float2(0, 0);
  if (!(prev.w > 1e-6)) return false;
  cam = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv;
  return true;
}
// Colours compared tone-mapped: an HDR picture's bright glow weighs as much as a dim one.
float3 Tone(float3 c) { c = max(c, 0); return c / (1 + c); }
float Differ(float3 x, float3 y) { const float3 d = abs(Tone(x) - Tone(y)); return max(d.r, max(d.g, d.b)); }
bool Inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
// Stays on the screen (by colour): two guesses for where the 5 x 5 pixels around it were a frame ago, matched as
// blocks: in place (it stays on the screen), or where the camera's own motion takes the scene behind it. Held when
// staying matches clearly better: the glow of a sight (no depth, no motion vector), the weapon itself. A local optical
// flow with two candidates only, in a narrow band (BesideNear first): one pixel compared alone held the shimmer of a
// dark floor and grain beside the weapon (Cyberpunk 2077, 2026-12-15). A scene with too little texture to tell the
// two apart (world small) is left alone.
bool StaysByColour(uint2 at, int2 q) {
  const float2 uv = (float2(at) + 0.5) / float2(size);
  float2 cam;
  if (!CameraMotion(uv, Depth[q], cam) || length(cam) < 1.5 * min_uv || !Inside(uv + cam)) return false;
  const int2 from = int2((uv + cam) * float2(size));
  float still = 0, world = 0;
  [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x) {
      const int2 o = int2(x, y);
      const int2 a = clamp(int2(at) + o, int2(0, 0), int2(size) - 1);
      const float3 now = Now[a].rgb;
      still += Differ(now, Was[a].rgb);
      world += Differ(now, Was[clamp(from + o, int2(0, 0), int2(size) - 1)].rgb);
    }
  // (Sums of 25: world > 2 is a mean difference over 0.08.)
  return world > 2.0 && still < 0.25 * world;
}
// Near something held by its depth, within about 24 pixels of the picture: what is far from the weapon and stays on
// the screen is a screen effect, a reflection, not held.
bool BesideNear(int2 q) {
  static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
  const float scale = float(depth_size.x) / float(size.x);
  [unroll] for (int k = 1; k <= 3; ++k) {
    const int step = max(1, int(8.0 * k * scale));
    [unroll] for (int i = 0; i < 8; ++i) {
      const int2 p = clamp(q + kDirs[i] * step, int2(0, 0), int2(depth_size) - 1);
      if (NearAt(Depth[p])) return true;
    }
  }
  return false;
}
// Moves with the camera: where the camera's own motion moves the scene (its clipToPrevClip, from the depth), the
// game's motion vector says the pixel stays (Streamline's: to the previous frame, times mvecScale in UV; with the
// camera's motion in it, or without). The weapon, the player in third person, a sight's glow drawn without depth.
bool Moving(int2 p) {
  const float d = Depth[p];
  if (DistanceAt(d) >= reach) return false;
  const float2 uv = (float2(p) + 0.5) / float2(depth_size);
  float2 cam;
  if (!CameraMotion(uv, d, cam)) return false;
  const float moved = length(cam);
  if (!(moved >= min_uv)) return false;
  const int2 m = clamp(int2(uv * float2(mv_size)), int2(0, 0), int2(mv_size) - 1);
  const float2 mv = Motion[m] * mv_scale;
  const float2 total = camera_included != 0 ? mv : mv + cam;
  return length(total) < 0.3 * moved;
}
bool NearDepth(int2 p) { return NearAt(Depth[p]) || NearAt(Before[p]); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const int2 q = int2((float2(id.xy) + 0.5) * float2(depth_size) / float2(size));
  // Two depth texels around, and `grow` more (HoldGrowPx): a sight's glow drawn without depth beside the weapon
  // (Cyberpunk 2077, 2026-12-15). Past two, sampled sparsely: at most 7 x 7.
  const int r = 2 + int(grow), s = max(1, (2 * r + 5) / 6), n = (2 * r + s - 1) / s;
  bool near = false, moved = false;
  [loop] for (int i = 0; i <= n && !near && !moved; ++i)
    [loop] for (int j = 0; j <= n && !near && !moved; ++j) {
      const int2 p = clamp(q + int2(min(j * s, 2 * r) - r, min(i * s, 2 * r) - r), int2(0, 0), int2(depth_size) - 1);
      near = NearDepth(p);
      if (!near && (moving & 1) != 0) moved = Moving(p);
    }
  // By colour: this frame only, never remembered (remembered, what it found wrongly while walking stayed until the
  // next turn, a block of the scene frozen beside the arm, Cyberpunk 2077, 2026-12-15).
  const bool by_colour = !near && !moved && (moving & 2) != 0 && BesideNear(q) && StaysByColour(id.xy, q);
  // What moved with the camera, remembered (in the picture's place: the weapon and the player stay there), fading
  // by `decay` a present: each turn finds part of them (in third person the camera circles a point near the player,
  // and what is near that point hardly moves either way), and the parts add up (RESIDENT EVIL requiem, 2026-12-15).
  float kept = 0;
  if (remember != 0) {
    const float was = Memory[id.xy];
    kept = max(moved ? 1.0 : 0.0, (was == was ? was : 0.0) * decay);
    Memory[id.xy] = kept;
  }
  const bool held = near || moved || by_colour || kept >= 0.5;
  if (held && (id.x & 3) == 0 && (id.y & 3) == 0) Count.InterlockedAdd(slot * 4, 1);
  Mask[id.xy] = held ? 1.0 : 0.0;
}
)";
  // [FrameWarp] Debug: the warped picture with what is held tinted green and the HUD found magenta.
  static constexpr char kDebugShader[] = R"(
Texture2D<float> Held : register(t0);
Texture2D<float4> Ui : register(t1);
RWTexture2D<float4> Out : register(u0);
cbuffer Params : register(b0) { uint2 size; uint held; uint hud; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  float4 c = Out[id.xy];
  if (held != 0 && Held[id.xy] > 0.5) c.rgb = lerp(c.rgb, float3(0, 1, 0), 0.4);
  if (hud != 0 && Ui[id.xy].a > 0.5) c.rgb = lerp(c.rgb, float3(1, 0, 1), 0.4);
  Out[id.xy] = c;
}
)";
  // 1.13.0, [FrameWarp] Background: the scene behind what is held, kept from the frames before. Each new frame of the
  // depth: where nothing is held, its picture without the HUD and its depth; where something is, what was kept a frame
  // ago, followed back with the camera (its clipToPrevClip) and the depth kept (a few times, as EdgeFix does). Held in
  // place, the player and the weapon cover the scene the turn brings beside them; there EdgeFix shows it from here,
  // seen while the camera turned, rather than the scene NVIDIA's runtime makes up (a smear). `keep` 0: a frame was
  // missed, what was kept is forgotten. Depth -1: nothing kept there.
  static constexpr char kBackgroundShader[] = R"(
Texture2D<float4> Scene : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float> Held : register(t2);
Texture2D<float4> OldColour : register(t3);
Texture2D<float> OldDepth : register(t4);
RWTexture2D<float4> NewColour : register(u0);
RWTexture2D<float> NewDepth : register(u1);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) { uint2 size; uint2 depth_size; uint keep; uint3 pad; row_major float4x4 to_prev; };
// Held, or within 6 pixels of it: the mask comes from a smaller depth, and the weapon's own edge lies just outside
// it. Kept as scene, that edge was laid beside the weapon in the turn, its shadow (Cyberpunk 2077, 2026-12-15).
bool HeldNear(int2 p) {
  static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
  if (Held[p] >= 0.5) return true;
  [unroll] for (int i = 0; i < 8; ++i)
    [unroll] for (int r = 3; r <= 6; r += 3) {
      const int2 q = clamp(p + kDirs[i] * r, int2(0, 0), int2(size) - 1);
      if (Held[q] >= 0.5) return true;
    }
  return false;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  if (!HeldNear(int2(id.xy))) {
    const int2 q = clamp(int2((float2(id.xy) + 0.5) * float2(depth_size) / float2(size)), int2(0, 0), int2(depth_size) - 1);
    NewColour[id.xy] = float4(Scene[id.xy].rgb, 1);
    NewDepth[id.xy] = Depth[q];
    return;
  }
  NewColour[id.xy] = float4(0, 0, 0, 0);
  NewDepth[id.xy] = -1;
  if (keep == 0) return;
  const float2 uv = (float2(id.xy) + 0.5) / float2(size);
  float d = OldDepth[id.xy];
  float2 p = uv;
  [unroll] for (int i = 0; i < 3; ++i) {
    if (!(d >= 0)) return;
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), to_prev);
    if (!(prev.w > 1e-6)) return;
    p = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5);
    if (any(p < 0) || any(p > 1)) return;
    d = OldDepth[clamp(int2(p * float2(size)), int2(0, 0), int2(size) - 1)];
  }
  if (!(d >= 0)) return;
  // Between pixels, not the nearest: a slow turn moves the scene less than half a pixel a frame, and taken from the
  // nearest it never moved at all, a scene kept stale beside the arm (Cyberpunk 2077, 2026-12-15). Alpha says how
  // much of it was kept: a neighbour with nothing kept would darken it.
  const float4 c = OldColour.SampleLevel(Linear, p, 0);
  if (c.a < 0.75) return;
  NewColour[id.xy] = float4(c.rgb / c.a, 1);
  NewDepth[id.xy] = d;
}
)";
  static constexpr UINT kPerSlot = 52;  // descriptors a slot: the composition's 4 (from 4), the hold's 4 (8), debug 3
                                       // (12), the hold's motion vectors (15) and memory (16), its two pictures (17),
                                       // (19 unused), the mask's 5 (20), the depth's 2 (25), the weapon's layer 7 (27),
                                       // the edges' and holes' 11 (34), the background's 7 (45)
  static constexpr UINT kEdgeAt = 34;
  static constexpr UINT kBackgroundAt = 45;
  static constexpr UINT kHoldConstants = 36;  // sizes, the projection's three and the distance, slot, grow, motion's
                                              // flags, scale and size, reach, the least motion, to the previous clip
  static constexpr UINT kEdgeConstants = 60;  // three matrices, sizes, far plane, flags, padding, the projection's four
  static constexpr UINT kMaskAt = 20;
  static constexpr float kMaskTolerance = 3.0f / 255.0f;
  static constexpr double kMaskMostShare = 0.5;  // more of the picture than this is not a HUD
  static constexpr int kMaskStrikes = 30;        // passes in a row over it before the mask is off

  static DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
      case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
      default: return f;
    }
  }
  bool MaskFail(const char* what) {
    mask_off_ = true;
    Log((std::string("the HUD cannot be found from the game's picture without it (") + what + "); it moves with the warp.").c_str());
    return false;
  }
  bool MaskReady() {
    if (mask_pipeline_) return true;
    if (mask_off_) return false;
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (compile == nullptr) return MaskFail("d3dcompiler_47.dll is missing");
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(compile(kMaskShader, sizeof(kMaskShader) - 1, "framewarp_hud_mask", nullptr, nullptr, "main", "cs_5_0",
                       D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
      return MaskFail("shader");
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 2};
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0, 0, 4};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable = {2, ranges};
    D3D12_ROOT_SIGNATURE_DESC desc{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    // From d3d12.dll at run time: every target that builds addon.cpp links without d3d12.lib.
    auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
    if (serialize == nullptr || FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mask_root_))))
      return MaskFail("root signature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = mask_root_.Get();
    pso.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kPerSlot,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&mask_heap_)))) return MaskFail("descriptor heap");
    mask_increment_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
      D3D12_HEAP_PROPERTIES props{type};
      D3D12_RESOURCE_DESC d{};
      d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      d.Width = 2 * kSlots * sizeof(uint32_t);  // the HUD's counts, then the hold's
      d.Height = d.DepthOrArraySize = d.MipLevels = 1;
      d.SampleDesc.Count = 1;
      d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      d.Flags = flags;
      return SUCCEEDED(device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)));
    };
    void* mask_mapped = nullptr;
    if (!buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST,
                mask_counter_) ||
        !buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, mask_readback_) ||
        FAILED(mask_readback_->Map(0, nullptr, &mask_mapped)) ||
        FAILED(list_.As(&list2_)))
      return MaskFail("counter");
    mask_counts_ = static_cast<const volatile uint32_t*>(mask_mapped);
    if (FAILED(device_->CreateComputePipelineState(&pso, IID_PPV_ARGS(&mask_pipeline_)))) return MaskFail("pipeline");
    // The composition for generated frames; without it they keep the generated picture under the HUD.
    Microsoft::WRL::ComPtr<ID3DBlob> compose_code, compose_blob;
    D3D12_DESCRIPTOR_RANGE compose_ranges[2]{};
    compose_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    compose_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3};
    parameters[0].Constants = {0, 0, 2};
    parameters[1].DescriptorTable = {2, compose_ranges};
    if (SUCCEEDED(compile(kComposeShader, sizeof(kComposeShader) - 1, "framewarp_hud_compose", nullptr, nullptr, "main",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compose_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &compose_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, compose_blob->GetBufferPointer(), compose_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&compose_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC compose{};
      compose.pRootSignature = compose_root_.Get();
      compose.CS = {compose_code->GetBufferPointer(), compose_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&compose, IID_PPV_ARGS(&compose_pipeline_)))) compose_root_.Reset();
    }
    // The hold of what is near.
    Microsoft::WRL::ComPtr<ID3DBlob> hold_code, hold_blob;
    D3D12_DESCRIPTOR_RANGE hold_ranges[5]{};
    hold_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    hold_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2};
    hold_ranges[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 7};  // the motion vectors, at 15
    hold_ranges[3] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 0, 8};  // the memory of what moved with the camera, at 16
    hold_ranges[4] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 3, 0, 9};  // the two pictures for the colour, at 17 and 18
    parameters[0].Constants = {0, 0, kHoldConstants};
    parameters[1].DescriptorTable = {5, hold_ranges};
    if (SUCCEEDED(compile(kHoldShader, sizeof(kHoldShader) - 1, "framewarp_hold", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &hold_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &hold_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, hold_blob->GetBufferPointer(), hold_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&hold_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC hold{};
      hold.pRootSignature = hold_root_.Get();
      hold.CS = {hold_code->GetBufferPointer(), hold_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&hold, IID_PPV_ARGS(&hold_pipeline_)))) hold_root_.Reset();
    }
    if (!hold_pipeline_) Log("what is near cannot be held (the shader); it moves with the warp.");
    // The debug tint.
    Microsoft::WRL::ComPtr<ID3DBlob> debug_code, debug_blob;
    D3D12_DESCRIPTOR_RANGE debug_ranges[2]{};
    debug_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    debug_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2};
    parameters[0].Constants = {0, 0, 4};
    parameters[1].DescriptorTable = {2, debug_ranges};
    if (SUCCEEDED(compile(kDebugShader, sizeof(kDebugShader) - 1, "framewarp_debug", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &debug_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &debug_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, debug_blob->GetBufferPointer(), debug_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&debug_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC dbg{};
      dbg.pRootSignature = debug_root_.Get();
      dbg.CS = {debug_code->GetBufferPointer(), debug_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&dbg, IID_PPV_ARGS(&debug_pipeline_)))) debug_root_.Reset();
    }
    // The edges: a static linear sampler, its own root signature.
    Microsoft::WRL::ComPtr<ID3DBlob> edge_code, edge_blob;
    D3D12_DESCRIPTOR_RANGE edge_ranges[2]{};
    edge_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 10, 0, 0, 0};
    edge_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 10};
    parameters[0].Constants = {0, 0, kEdgeConstants};
    parameters[1].DescriptorTable = {2, edge_ranges};
    D3D12_STATIC_SAMPLER_DESC linear{};
    linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linear.MaxLOD = D3D12_FLOAT32_MAX;
    linear.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC edge_desc{2, parameters, 1, &linear, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (SUCCEEDED(compile(kEdgeShader, sizeof(kEdgeShader) - 1, "framewarp_edges", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &edge_code, &errors)) &&
        SUCCEEDED(serialize(&edge_desc, D3D_ROOT_SIGNATURE_VERSION_1, &edge_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, edge_blob->GetBufferPointer(), edge_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&edge_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC edge{};
      edge.pRootSignature = edge_root_.Get();
      edge.CS = {edge_code->GetBufferPointer(), edge_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&edge, IID_PPV_ARGS(&edge_pipeline_)))) edge_root_.Reset();
    }
    if (!edge_pipeline_) Log("the picture's edges are left to NVIDIA's runtime (the edge shader).");
    // The scene kept behind what is held.
    Microsoft::WRL::ComPtr<ID3DBlob> bg_code, bg_blob;
    D3D12_DESCRIPTOR_RANGE bg_ranges[2]{};
    bg_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
    bg_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 5};
    parameters[0].Constants = {0, 0, 24};
    parameters[1].DescriptorTable = {2, bg_ranges};
    if (SUCCEEDED(compile(kBackgroundShader, sizeof(kBackgroundShader) - 1, "framewarp_background", nullptr, nullptr,
                          "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bg_code, &errors)) &&
        SUCCEEDED(serialize(&edge_desc, D3D_ROOT_SIGNATURE_VERSION_1, &bg_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, bg_blob->GetBufferPointer(), bg_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&bg_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC bp{};
      bp.pRootSignature = bg_root_.Get();
      bp.CS = {bg_code->GetBufferPointer(), bg_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&bp, IID_PPV_ARGS(&bg_pipeline_)))) bg_root_.Reset();
    }
    if (!bg_pipeline_) Log("the scene behind what is held is left to NVIDIA's runtime (the background shader).");
    // A depth of 24 bits into R32_FLOAT.
    Microsoft::WRL::ComPtr<ID3DBlob> depth_code, depth_blob;
    D3D12_DESCRIPTOR_RANGE depth_ranges[2]{};
    depth_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    depth_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
    parameters[0].Constants = {0, 0, 2};
    parameters[1].DescriptorTable = {2, depth_ranges};
    if (SUCCEEDED(compile(kDepthShader, sizeof(kDepthShader) - 1, "framewarp_depth24", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &depth_code, &errors)) &&
        SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &depth_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, depth_blob->GetBufferPointer(), depth_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&depth_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC dp{};
      dp.pRootSignature = depth_root_.Get();
      dp.CS = {depth_code->GetBufferPointer(), depth_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&dp, IID_PPV_ARGS(&depth_pipeline_)))) depth_root_.Reset();
    }
    // The weapon's layer (a static linear sampler, as the edges').
    Microsoft::WRL::ComPtr<ID3DBlob> layer_code, layer_blob;
    D3D12_DESCRIPTOR_RANGE layer_ranges[2]{};
    layer_ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
    layer_ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 5};
    parameters[0].Constants = {0, 0, 20};
    parameters[1].DescriptorTable = {2, layer_ranges};
    if (SUCCEEDED(compile(kLayerShader, sizeof(kLayerShader) - 1, "framewarp_weapon_layer", nullptr, nullptr, "main",
                          "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &layer_code, &errors)) &&
        SUCCEEDED(serialize(&edge_desc, D3D_ROOT_SIGNATURE_VERSION_1, &layer_blob, &errors)) &&
        SUCCEEDED(device_->CreateRootSignature(0, layer_blob->GetBufferPointer(), layer_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&layer_root_)))) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC lp{};
      lp.pRootSignature = layer_root_.Get();
      lp.CS = {layer_code->GetBufferPointer(), layer_code->GetBufferSize()};
      if (FAILED(device_->CreateComputePipelineState(&lp, IID_PPV_ARGS(&layer_pipeline_)))) layer_root_.Reset();
    }
    Log(compose_pipeline_ ? "the HUD is found from the game's picture without it."
                          : "the HUD is found from the game's picture without it (not under generated frames' HUD).");
    return true;
  }
  // Records the pass on `l` into ui_ (left in kRead). `scene` in kRead, the back buffer's size.
  bool HudMask(ID3D12GraphicsCommandList* l, ID3D12Resource* scene, uint32_t slot) {
    if (mask_off_ || !ui_ || !MaskReady()) return false;
    const D3D12_RESOURCE_DESC sd = scene->GetDesc(), bd = colour_->GetDesc();
    if (sd.Width != bd.Width || sd.Height != bd.Height) return false;
    if (!hud_history_) return false;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + kMaskAt) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + kMaskAt) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = Typed(bd.Format);
    device_->CreateShaderResourceView(colour_.Get(), &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = Typed(sd.Format);
    device_->CreateShaderResourceView(scene, &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(bd.Format);
    device_->CreateUnorderedAccessView(ui_.Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.Buffer.NumElements = kSlots;
    raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(mask_counter_.Get(), nullptr, &raw, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC history{};
    history.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    history.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(hud_history_.Get(), nullptr, &history, cpu);
    // This slot's count from zero (the counter rests in COPY_DEST).
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER zero{mask_counter_->GetGPUVirtualAddress() + slot * sizeof(uint32_t), 0};
    list2_->WriteBufferImmediate(1, &zero, nullptr);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, ui_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(mask_root_.Get());
    l->SetPipelineState(mask_pipeline_.Get());
    const uint32_t width = static_cast<uint32_t>(bd.Width), height = bd.Height;
    uint32_t constants[4] = {width, height, 0, slot};
    std::memcpy(&constants[2], &kMaskTolerance, sizeof(float));
    l->SetComputeRoot32BitConstants(0, 4, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    Barrier(l, ui_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(mask_readback_.Get(), slot * sizeof(uint32_t), mask_counter_.Get(), slot * sizeof(uint32_t),
                        sizeof(uint32_t));
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    mask_samples_ = uint64_t{(width + 3) / 4} * ((height + 3) / 4);
    return true;
  }
  // Records into scene_ (left in kRead) the generated picture with scene under the HUD found last (ui_).
  bool Compose(ID3D12GraphicsCommandList* l, ID3D12Resource* scene, uint32_t slot, ID3D12Resource* alpha = nullptr) {
    if (alpha == nullptr) alpha = ui_.Get();
    if (!compose_pipeline_ || alpha == nullptr || !scene_) return false;
    const D3D12_RESOURCE_DESC sd = scene->GetDesc(), bd = colour_->GetDesc();
    if (sd.Width != bd.Width || sd.Height != bd.Height) return false;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 4) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 4) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    for (ID3D12Resource* r : {colour_.Get(), scene, alpha}) {
      srv.Format = Typed(r->GetDesc().Format);
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(bd.Format);
    device_->CreateUnorderedAccessView(scene_.Get(), nullptr, &uav, cpu);
    Barrier(l, scene_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(compose_root_.Get());
    l->SetPipelineState(compose_pipeline_.Get());
    const uint32_t constants[2] = {static_cast<uint32_t>(bd.Width), bd.Height};
    l->SetComputeRoot32BitConstants(0, 2, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((constants[0] + 7) / 8, (constants[1] + 7) / 8, 1);
    Barrier(l, scene_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    composed_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  // Records into nowarp_ (left in kRead) what is nearer than in.hold_near_m, from in.depth (kRead).
  bool Hold(ID3D12GraphicsCommandList* l, const Inputs& in, uint32_t slot) {
    if (!nowarp_ || !MaskReady() || !hold_pipeline_) return false;
    const D3D12_RESOURCE_DESC dd = in.depth->GetDesc();
    const DXGI_FORMAT format = dd.Format == DXGI_FORMAT_R32_TYPELESS || dd.Format == DXGI_FORMAT_D32_FLOAT
                                   ? DXGI_FORMAT_R32_FLOAT
                                   : dd.Format == DXGI_FORMAT_R16_TYPELESS || dd.Format == DXGI_FORMAT_D16_UNORM
                                         ? DXGI_FORMAT_R16_UNORM
                                         : dd.Format;
    if (format != DXGI_FORMAT_R32_FLOAT && format != DXGI_FORMAT_R16_UNORM && format != DXGI_FORMAT_R16_FLOAT) return false;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 8) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 8) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = format;
    device_->CreateShaderResourceView(in.depth, &srv, cpu);
    cpu.ptr += mask_increment_;
    // (The same depth twice when there is no frame before of the same kind.)
    ID3D12Resource* before = in.depth;
    if (in.depth_before != nullptr) {
      const D3D12_RESOURCE_DESC bd2 = in.depth_before->GetDesc();
      if (bd2.Width == dd.Width && bd2.Height == dd.Height && bd2.Format == dd.Format) before = in.depth_before;
    }
    device_->CreateShaderResourceView(before, &srv, cpu);
    cpu.ptr += mask_increment_;
    // The colour's two pictures: the picture's size, a camera to follow the scene with.
    const auto fits = [&](ID3D12Resource* r) {
      if (r == nullptr) return false;
      const D3D12_RESOURCE_DESC d = r->GetDesc();
      return d.Width == width_ && d.Height == height_;
    };
    bool camera = false;
    for (float v : in.clip_to_prev) camera = camera || v != 0;
    ID3D12Resource* colour = camera && in.hold_reach > 0 && fits(in.colour_now) && fits(in.colour_was) ? in.colour_now : nullptr;
    // The motion vectors, at 15 (8 + 7): a null view when there are none to read.
    {
      auto at = mask_heap_->GetCPUDescriptorHandleForHeapStart();
      at.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 15) * mask_increment_;
      D3D12_SHADER_RESOURCE_VIEW_DESC mv = srv;
      mv.Format = in.mvec != nullptr ? in.mvec->GetDesc().Format : DXGI_FORMAT_R16G16_FLOAT;
      device_->CreateShaderResourceView(in.mvec, &mv, at);
      // The memory, at 16: a null view without it (then not remembered).
      at.ptr += mask_increment_;
      D3D12_UNORDERED_ACCESS_VIEW_DESC mem{};
      mem.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      mem.Format = DXGI_FORMAT_R32_FLOAT;
      device_->CreateUnorderedAccessView(memory_.Get(), nullptr, &mem, at);
      // The two pictures for the colour, at 17 and 18: null views without them (then not looked for).
      for (ID3D12Resource* r : {colour, colour ? in.colour_was : nullptr}) {
        at.ptr += mask_increment_;
        D3D12_SHADER_RESOURCE_VIEW_DESC cv = srv;
        cv.Format = r != nullptr ? Typed(r->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
        device_->CreateShaderResourceView(r, &cv, at);
      }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R8_UNORM;
    device_->CreateUnorderedAccessView(nowarp_.Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.Buffer.FirstElement = kSlots;  // the hold's counts
    raw.Buffer.NumElements = kSlots;
    raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(mask_counter_.Get(), nullptr, &raw, cpu);
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER zero{
        mask_counter_->GetGPUVirtualAddress() + (kSlots + slot) * sizeof(uint32_t), 0};
    list2_->WriteBufferImmediate(1, &zero, nullptr);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, nowarp_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(hold_root_.Get());
    l->SetPipelineState(hold_pipeline_.Get());
    const float* p = in.drawn_proj.data();
    const uint32_t depth_w = in.depth_w ? in.depth_w : static_cast<uint32_t>(dd.Width);
    // HoldGrowPx in the depth's texels.
    const uint32_t grow = width_ != 0 ? static_cast<uint32_t>(uint64_t(in.hold_grow_px) * depth_w / width_) : 0;
    uint32_t constants[kHoldConstants]{width_, height_, depth_w, in.depth_h ? in.depth_h : dd.Height, 0, 0, 0, 0, slot, grow};
    const float values[4] = {p[10], p[14], p[11], in.hold_near_m};
    std::memcpy(&constants[4], values, sizeof(values));
    const bool moving = in.mvec != nullptr && in.mvec_w != 0 && in.mvec_h != 0 && in.hold_reach > 0;
    constants[10] = (moving ? 1u : 0u) | (colour != nullptr ? 2u : 0u);
    constants[11] = in.camera_motion_included ? 1u : 0u;
    std::memcpy(&constants[12], in.mvec_scale, 8);
    constants[14] = in.mvec_w;
    constants[15] = in.mvec_h;
    // The least motion of the camera there that says anything: two pixels of the picture.
    const float motion[3] = {in.hold_reach, width_ != 0 ? 2.0f / float(width_) : 0.0f, in.memory_decay};
    std::memcpy(&constants[16], motion, sizeof(motion));
    constants[19] = constants[10] != 0 && memory_ ? 1u : 0u;
    if (colour != nullptr) by_colour_.fetch_add(1, std::memory_order_relaxed);
    std::memcpy(&constants[20], in.clip_to_prev.data(), 64);
    l->SetComputeRoot32BitConstants(0, kHoldConstants, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    Barrier(l, nowarp_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(mask_readback_.Get(), (kSlots + slot) * sizeof(uint32_t), mask_counter_.Get(),
                        (kSlots + slot) * sizeof(uint32_t), sizeof(uint32_t));
    Barrier(l, mask_counter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    hold_samples_ = uint64_t{(width_ + 3) / 4} * ((height_ + 3) / 4);
    return true;
  }
  // Tints output_ (in UNORDERED_ACCESS, left so): what is held green, the HUD found magenta.
  // Records the weapon's layer on `l` from Hold's mask (nowarp_, kRead): layer_scene_ and layer_ui_ (left in kRead).
  bool Layer(ID3D12GraphicsCommandList* l, const Inputs& in, ID3D12Resource* scene, ID3D12Resource* ui, uint32_t slot) {
    if (!layer_pipeline_ || !layer_scene_ || !layer_ui_ || !nowarp_) return false;
    float to_newer[32]{};
    bool newer = false;
    if (in.newer != nullptr) {
      const D3D12_RESOURCE_DESC nd = in.newer->GetDesc();
      newer = nd.Width == width_ && nd.Height == height_ &&
              math::MatrixBuffer(in.drawn_view.data(), in.drawn_proj.data(), in.newer_view.data(), in.newer_proj.data(),
                                 to_newer);
    }
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 27) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 27) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    ID3D12Resource* views[5] = {scene, colour_.Get(), nowarp_.Get(), ui, newer ? in.newer : scene};
    for (int i = 0; i < 5; ++i) {
      ID3D12Resource* r = views[i];
      srv.Format = i == 2 ? DXGI_FORMAT_R8_UNORM : r != nullptr ? Typed(r->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(colour_->GetDesc().Format);
    device_->CreateUnorderedAccessView(layer_scene_.Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    device_->CreateUnorderedAccessView(layer_ui_.Get(), nullptr, &uav, cpu);
    Barrier(l, layer_scene_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, layer_ui_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(layer_root_.Get());
    l->SetPipelineState(layer_pipeline_.Get());
    uint32_t constants[20]{};
    std::memcpy(constants, to_newer, 64);
    constants[16] = width_;
    constants[17] = height_;
    const float far_z = in.depth_inverted ? 0.001f : 0.999f;
    std::memcpy(&constants[18], &far_z, 4);
    constants[19] = (newer ? 1u : 0u) | (ui != nullptr ? 2u : 0u);
    l->SetComputeRoot32BitConstants(0, 20, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    Barrier(l, layer_scene_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, layer_ui_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    layered_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  // Records on `l` the depth's bits (R32_UINT, kRead) into depth_float_ (left in kRead).
  bool DepthAsFloat(ID3D12GraphicsCommandList* l, ID3D12Resource* bits, uint32_t slot) {
    if (!MaskReady() || !depth_pipeline_) return false;
    const D3D12_RESOURCE_DESC bd = bits->GetDesc();
    if (depth_float_) {
      const D3D12_RESOURCE_DESC fd = depth_float_->GetDesc();
      if (fd.Width != bd.Width || fd.Height != bd.Height) {
        WaitIdleAll();
        depth_float_.Reset();
      }
    }
    if (!depth_float_) {
      D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC d = bd;
      d.Format = DXGI_FORMAT_R32_FLOAT;
      d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&depth_float_))))
        return false;
      depth_float_->SetName(L"MFG Unlock Frame Warp depth (24 bits) as R32_FLOAT");
    }
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 25) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 25) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R32_UINT;
    device_->CreateShaderResourceView(bits, &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(depth_float_.Get(), nullptr, &uav, cpu);
    Barrier(l, depth_float_.Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(depth_root_.Get());
    l->SetPipelineState(depth_pipeline_.Get());
    const uint32_t constants[2] = {static_cast<uint32_t>(bd.Width), bd.Height};
    l->SetComputeRoot32BitConstants(0, 2, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((constants[0] + 7) / 8, (constants[1] + 7) / 8, 1);
    Barrier(l, depth_float_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    return true;
  }
  // Records the edges' and holes' pass on `l` over output_ (in UNORDERED_ACCESS, left so). `source` the picture the
  // runtime turned, `ui` the HUD it kept (or none), both in kRead.
  static DXGI_FORMAT DepthView(DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_D32_FLOAT:
      case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
      case DXGI_FORMAT_R16_TYPELESS:
      case DXGI_FORMAT_D16_UNORM:
      case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
      case DXGI_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
      default: return DXGI_FORMAT_UNKNOWN;
    }
  }
  void EdgeFix(ID3D12GraphicsCommandList* l, const Inputs& in, ID3D12Resource* source, ID3D12Resource* ui,
               const float* to_drawn, uint32_t slot) {
    if (!MaskReady() || !edge_pipeline_) return;
    const auto fits = [&](ID3D12Resource* r) {
      if (r == nullptr) return false;
      const D3D12_RESOURCE_DESC d = r->GetDesc();
      return d.Width == width_ && d.Height == height_;
    };
    float to_newer[32]{}, to_older[32]{};
    const bool newer = fits(in.newer) && math::MatrixBuffer(in.target_view.data(), in.target_proj.data(),
                                                            in.newer_view.data(), in.newer_proj.data(), to_newer);
    const bool older = fits(in.older) && math::MatrixBuffer(in.target_view.data(), in.target_proj.data(),
                                                            in.older_view.data(), in.older_proj.data(), to_older);
    // The depths, all of one size: the picture drawn's (which the runtime warped with), the newer frame's and the
    // older one's.
    const D3D12_RESOURCE_DESC dd = in.depth->GetDesc();
    const DXGI_FORMAT depth_format = DepthView(dd.Format);
    const auto same_depth = [&](ID3D12Resource* r) {
      if (r == nullptr || depth_format == DXGI_FORMAT_UNKNOWN) return false;
      const D3D12_RESOURCE_DESC d = r->GetDesc();
      return d.Width == dd.Width && d.Height == dd.Height && DepthView(d.Format) == depth_format;
    };
    const bool holes = in.fill_holes && depth_format != DXGI_FORMAT_UNKNOWN && (newer || older);
    const bool newer_depth = holes && newer && same_depth(in.newer_depth);
    const bool older_depth = holes && older && same_depth(in.older_depth);
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + kEdgeAt) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + kEdgeAt) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    ID3D12Resource* views[4] = {source, newer ? in.newer : source, ui, older ? in.older : source};
    for (ID3D12Resource* r : views) {
      // No HUD: a null view, which reads 0.
      srv.Format = r != nullptr ? Typed(r->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    ID3D12Resource* depths[3] = {in.depth, newer_depth ? in.newer_depth : in.depth, older_depth ? in.older_depth : in.depth};
    for (ID3D12Resource* r : depths) {
      // A depth that cannot be read as one: a null view (the holes are then off, flag 8).
      srv.Format = depth_format != DXGI_FORMAT_UNKNOWN ? depth_format : DXGI_FORMAT_R32_FLOAT;
      device_->CreateShaderResourceView(depth_format != DXGI_FORMAT_UNKNOWN ? r : nullptr, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    // The scene kept behind what is held (KeepBackground), in the depth's frame's place: the newer frame's on a
    // generated frame. Null views without it.
    const bool background = bg_ready_ && (!in.bg_is_newer || newer);
    srv.Format = DXGI_FORMAT_R8_UNORM;
    device_->CreateShaderResourceView(background ? nowarp_.Get() : nullptr, &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = background ? Typed(bg_colour_[bg_cur_]->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
    device_->CreateShaderResourceView(background ? bg_colour_[bg_cur_].Get() : nullptr, &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateShaderResourceView(background ? bg_depth_[bg_cur_].Get() : nullptr, &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(output_->GetDesc().Format);
    device_->CreateUnorderedAccessView(output_.Get(), nullptr, &uav, cpu);
    D3D12_RESOURCE_BARRIER after_runtime{};
    after_runtime.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    after_runtime.UAV.pResource = output_.Get();
    l->ResourceBarrier(1, &after_runtime);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(edge_root_.Get());
    l->SetPipelineState(edge_pipeline_.Get());
    uint32_t constants[kEdgeConstants]{};
    std::memcpy(constants, to_drawn, 64);
    std::memcpy(constants + 16, to_newer, 64);
    std::memcpy(constants + 32, to_older, 64);
    constants[48] = width_;
    constants[49] = height_;
    constants[50] = in.depth_w ? in.depth_w : static_cast<uint32_t>(dd.Width);
    constants[51] = in.depth_h ? in.depth_h : dd.Height;
    const float far_z = in.depth_inverted ? 0.001f : 0.999f;
    std::memcpy(&constants[52], &far_z, 4);
    constants[53] = (newer ? 1u : 0u) | (ui != nullptr ? 2u : 0u) | (older ? 4u : 0u) | (holes ? 8u : 0u) |
                    (newer_depth ? 16u : 0u) | (older_depth ? 32u : 0u) | (in.debug ? 64u : 0u) |
                    (background ? 128u : 0u) | (background && in.bg_is_newer ? 256u : 0u);
    const float* p = in.drawn_proj.data();
    const float lin[4] = {p[10], p[11], p[14], p[15]};
    std::memcpy(&constants[56], lin, sizeof(lin));
    std::memcpy(&constants[54], &in.hold_near_m, 4);
    l->SetComputeRoot32BitConstants(0, kEdgeConstants, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    l->ResourceBarrier(1, &after_runtime);
    if (newer) edges_newer_.fetch_add(1, std::memory_order_relaxed);
    if (older) edges_older_.fetch_add(1, std::memory_order_relaxed);
    if (holes) holes_.fetch_add(1, std::memory_order_relaxed);
    if (background) bg_used_.fetch_add(1, std::memory_order_relaxed);
  }
  // Records on `l` the scene kept behind what is held, once for each frame of the depth (Hold's mask, nowarp_, in
  // kRead): into the other of bg_colour_ and bg_depth_ (left in kRead), which becomes bg_cur_.
  bool KeepBackground(ID3D12GraphicsCommandList* l, const Inputs& in, uint32_t slot) {
    if (!bg_pipeline_ || !nowarp_ || in.bg_scene == nullptr) return false;
    for (int i = 0; i < 2; ++i)
      if (!bg_colour_[i] || !bg_depth_[i]) return false;
    const D3D12_RESOURCE_DESC sd = in.bg_scene->GetDesc(), dd = in.depth->GetDesc();
    if (sd.Width != width_ || sd.Height != height_) return false;
    const DXGI_FORMAT depth_format = DepthView(dd.Format);
    if (depth_format == DXGI_FORMAT_UNKNOWN) return false;
    if (bg_valid_ && in.bg_frame == bg_frame_) return true;  // kept already for this frame
    // Followed back a frame: only from the frame just before (a frame missed, and what was kept is forgotten).
    const bool keep = bg_valid_ && in.bg_frame == bg_frame_ + 1;
    const int from = bg_cur_, to = 1 - bg_cur_;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + kBackgroundAt) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + kBackgroundAt) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    const DXGI_FORMAT colour_format = Typed(bg_colour_[0]->GetDesc().Format);
    const std::pair<ID3D12Resource*, DXGI_FORMAT> views[5] = {{in.bg_scene, Typed(sd.Format)},
                                                              {in.depth, depth_format},
                                                              {nowarp_.Get(), DXGI_FORMAT_R8_UNORM},
                                                              {bg_colour_[from].Get(), colour_format},
                                                              {bg_depth_[from].Get(), DXGI_FORMAT_R32_FLOAT}};
    for (const auto& [r, format] : views) {
      srv.Format = format;
      device_->CreateShaderResourceView(r, &srv, cpu);
      cpu.ptr += mask_increment_;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = colour_format;
    device_->CreateUnorderedAccessView(bg_colour_[to].Get(), nullptr, &uav, cpu);
    cpu.ptr += mask_increment_;
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(bg_depth_[to].Get(), nullptr, &uav, cpu);
    Barrier(l, bg_colour_[to].Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(l, bg_depth_[to].Get(), kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(bg_root_.Get());
    l->SetPipelineState(bg_pipeline_.Get());
    uint32_t constants[24]{width_, height_, in.depth_w ? in.depth_w : static_cast<uint32_t>(dd.Width),
                           in.depth_h ? in.depth_h : dd.Height, keep ? 1u : 0u};
    std::memcpy(&constants[8], in.clip_to_prev.data(), 64);
    l->SetComputeRoot32BitConstants(0, 24, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    Barrier(l, bg_colour_[to].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    Barrier(l, bg_depth_[to].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);
    bg_cur_ = to;
    bg_frame_ = in.bg_frame;
    bg_valid_ = true;
    return true;
  }
  void Tint(ID3D12GraphicsCommandList* l, bool held, bool hud, uint32_t slot) {
    if (!MaskReady() || !debug_pipeline_ || !nowarp_ || !ui_) return;
    auto cpu = mask_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = mask_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (static_cast<SIZE_T>(slot) * kPerSlot + 12) * mask_increment_;
    gpu.ptr += (static_cast<UINT64>(slot) * kPerSlot + 12) * mask_increment_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R8_UNORM;
    device_->CreateShaderResourceView(nowarp_.Get(), &srv, cpu);
    cpu.ptr += mask_increment_;
    srv.Format = Typed(ui_->GetDesc().Format);
    device_->CreateShaderResourceView(ui_.Get(), &srv, cpu);
    cpu.ptr += mask_increment_;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = Typed(output_->GetDesc().Format);
    device_->CreateUnorderedAccessView(output_.Get(), nullptr, &uav, cpu);
    D3D12_RESOURCE_BARRIER after_runtime{};
    after_runtime.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    after_runtime.UAV.pResource = output_.Get();
    l->ResourceBarrier(1, &after_runtime);
    ID3D12DescriptorHeap* heaps[] = {mask_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(debug_root_.Get());
    l->SetPipelineState(debug_pipeline_.Get());
    const uint32_t constants[4] = {width_, height_, held ? 1u : 0u, hud ? 1u : 0u};
    l->SetComputeRoot32BitConstants(0, 4, constants, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    l->ResourceBarrier(1, &after_runtime);
  }
  // A finished pass's share of HUD; too much for kMaskStrikes passes in a row and the mask is off.
  void Measure(uint32_t slot) {
    if (mask_counts_ == nullptr || mask_samples_ == 0) return;
    const double share = double(mask_counts_[slot]) / double(mask_samples_);
    share_permille_.store(static_cast<uint32_t>(share * 1000), std::memory_order_relaxed);
    strikes_ = share > kMaskMostShare ? strikes_ + 1 : 0;
    if (strikes_ >= kMaskStrikes && !mask_off_) {
      char text[64];
      std::snprintf(text, sizeof(text), "%.0f%% of the picture differs", share * 100);
      MaskFail(text);
    }
  }

  // The first warps say each step in the log, so a fault that ends the game still shows where it was.
  void Step(const char* name) {
    step_.store(name, std::memory_order_relaxed);
    if (*name != 0 && warps_.load(std::memory_order_relaxed) < 2) Log((std::string("step: ") + name).c_str());
  }
  static void Log(const char* text) {
    reshade::log::message(reshade::log::level::info, (std::string("mfgunlock: Frame Warp: ") + text).c_str());
  }
  static std::string Hex(int v) {
    char t[16];
    std::snprintf(t, sizeof(t), "%08X", static_cast<unsigned>(v));
    return t;
  }
  State Set(State s, const char* why) {
    state_ = s;
    why_ = why;
    reshade::log::message(reshade::log::level::warning, (std::string("mfgunlock: Frame Warp: ") + why).c_str());
    return s;
  }
  bool Fail(const char* what) {
    Set(State::kFailed, (std::string("NVIDIA's runtime: ") + what + "; Frame Warp is off for this session.").c_str());
    return false;
  }

  // THE FINALS' copy in each Steam library (libraryfolders.vdf), where the game keeps it.
  static std::vector<std::filesystem::path> FinalsCopies() {
    std::vector<std::filesystem::path> found;
    wchar_t steam[MAX_PATH]{};
    DWORD size = sizeof(steam);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, steam, &size) !=
        ERROR_SUCCESS)
      return found;
    std::vector<std::filesystem::path> libraries{std::filesystem::path(steam)};
    std::ifstream vdf(std::filesystem::path(steam) / L"steamapps" / L"libraryfolders.vdf");
    for (std::string line; std::getline(vdf, line);) {
      const auto key = line.find("\"path\"");
      if (key == std::string::npos) continue;
      const auto open = line.find('"', key + 6), close = open == std::string::npos ? open : line.find('"', open + 1);
      if (open == std::string::npos || close == std::string::npos) continue;
      std::string value = line.substr(open + 1, close - open - 1);
      std::string unescaped;
      for (size_t i = 0; i < value.size(); ++i) unescaped += value[i] == '\\' && i + 1 < value.size() && value[i + 1] == '\\' ? value[++i] : value[i];
      wchar_t wide[MAX_PATH]{};
      MultiByteToWideChar(CP_UTF8, 0, unescaped.c_str(), -1, wide, MAX_PATH);
      libraries.emplace_back(wide);
    }
    for (const auto& library : libraries)
      found.push_back(library / L"steamapps" / L"common" / L"THE FINALS" / L"Engine" / L"Plugins" / L"Runtime" /
                      L"Nvidia" / L"StreamlineCore" / L"Binaries" / L"ThirdParty" / L"Win64" / L"nvngx_latewarp.dll");
    return found;
  }

  // nvngx_latewarp.dll copied beside the shim as nvngx_latewarp_mfgunlock.dll (again when the source changed).
  std::wstring OwnCopy() const {
    std::error_code error;
    const auto target = std::filesystem::path(shim_).parent_path() / L"nvngx_latewarp_mfgunlock.dll";
    const auto source_size = std::filesystem::file_size(path_, error);
    if (error) return {};
    const auto source_time = std::filesystem::last_write_time(path_, error);
    if (error) return {};
    std::error_code e2;
    const bool same = std::filesystem::exists(target, e2) && std::filesystem::file_size(target, e2) == source_size &&
                      std::filesystem::last_write_time(target, e2) == source_time;
    if (!same) {
      // A copy still loaded from an earlier session cannot be replaced: then the one there is used if it matches.
      if (!std::filesystem::copy_file(path_, target, std::filesystem::copy_options::overwrite_existing, e2)) return {};
      std::filesystem::last_write_time(target, source_time, e2);
    }
    return target.wstring();
  }

  bool Start(ID3D12Device* device) {
    const HMODULE shim = LoadLibraryW(shim_.c_str());
    // A copy of MFG Unlock's own, under another name: the game's NGX loads the file beside the game too, and one
    // module is one runtime. In Cyberpunk 2077 (2026-12-13) the game's NGX had nvngx_latewarp.dll loaded before
    // Frame Warp started; sharing it, the runtime's descriptor heap went from under the warp (a fault in
    // SetDescriptorHeaps, or "NvAPI_D3D12_LaunchCubinShader failed"), and its log went to the game's Streamline
    // (a fault at the game's exit, after Streamline unloaded).
    const std::wstring own = OwnCopy();
    if (own.empty()) return Fail("its own copy of nvngx_latewarp.dll could not be written");
    if (!mfgunlock::nr::internal::SignedByNvidia(own)) return Fail("its own copy of nvngx_latewarp.dll is not NVIDIA's");
    const HMODULE snippet = LoadLibraryExW(own.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    snippet_ = snippet;
    if (!shim || !snippet) return Fail(!shim ? "mfgunlock_nvngx.dll did not load" : "nvngx_latewarp.dll did not load");
    const auto init = reinterpret_cast<ShimInit>(GetProcAddress(shim, "MfgNr_Init"));
    create_ = reinterpret_cast<ShimCreate>(GetProcAddress(shim, "MfgNr_Create"));
    evaluate_ = reinterpret_cast<ShimEvaluate>(GetProcAddress(shim, "MfgNr_Evaluate"));
    release_ = reinterpret_cast<ShimRelease>(GetProcAddress(shim, "MfgNr_Release"));
    void* init_fn = GetProcAddress(snippet, "NVSDK_NGX_D3D12_Init_Ext");
    create_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_CreateFeature");
    evaluate_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_EvaluateFeature");
    release_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_ReleaseFeature");
    shutdown1_fn_ = GetProcAddress(snippet, "NVSDK_NGX_D3D12_Shutdown1");
    shutdown_device_ = reinterpret_cast<ShimShutdownDevice>(GetProcAddress(shim, "MfgNr_ShutdownDevice"));
    if (!init || !create_ || !evaluate_ || !release_ || !init_fn || !create_fn_ || !evaluate_fn_ || !release_fn_)
      return Fail("missing exports");
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    const int r = init(init_fn, 0x1000000ull, temp, device, kSnippetSdk, nullptr);
    if (r != 1) {
      Set(State::kRefused, ("the runtime refused this GPU or driver (Init 0x" + Hex(r) + ").").c_str());
      return false;
    }
    device_ = device;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return Fail("fence");
    D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (Slot& s : slots_) {
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
          FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                 nullptr, IID_PPV_ARGS(&s.matrices))) ||
          FAILED(s.matrices->Map(0, nullptr, reinterpret_cast<void**>(&s.mapped))))
        return Fail("command allocators");
      s.matrices->SetName(L"MFG Unlock Frame Warp matrices");
    }
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots_[0].allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&list_))) ||
        FAILED(list_->Close()))
      return Fail("command list");
    state_ = State::kReady;
    Log("NVIDIA's runtime started for the game's device.");
    return true;
  }

  // The copy and the output for a back buffer like `bd`. False when its format is not one the runtime can write.
  bool Pictures(const D3D12_RESOURCE_DESC& bd) {
    if (colour_ && picture_.Width == bd.Width && picture_.Height == bd.Height && picture_.Format == bd.Format) return true;
    if (bd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || bd.SampleDesc.Count != 1) return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{bd.Format};
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
      if (!format_said_) {
        format_said_ = true;
        char text[128];
        std::snprintf(text, sizeof(text), "the swap chain's format %d cannot be written by the warp; no warp.", int(bd.Format));
        Log(text);
      }
      return false;
    }
    if (colour_) {
      // (Lists that may name the old ones are done before they go.)
      for (const Slot& s : slots_)
        if (fence_->GetCompletedValue() < s.done) return false;
    }
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = bd.Width;
    d.Height = bd.Height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = bd.Format;
    d.SampleDesc.Count = 1;
    colour_.Reset();
    output_.Reset();
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&colour_))))
      return false;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                nullptr, IID_PPV_ARGS(&output_)))) {
      colour_.Reset();
      return false;
    }
    // The HUD found from the game's picture without it; none is fine (the HUD then moves with the warp).
    ui_.Reset();
    mask_tick_ = 0;
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&ui_))))
      ui_->SetName(L"MFG Unlock Frame Warp HUD found");
    layer_scene_.Reset();
    layer_ui_.Reset();
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&layer_scene_))))
      layer_scene_->SetName(L"MFG Unlock Frame Warp scene behind the weapon");
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&layer_ui_))))
      layer_ui_->SetName(L"MFG Unlock Frame Warp weapon and HUD layer");
    // The HUD found a real frame ago (alpha, R32_FLOAT: a format every card loads from a UAV), always a UAV.
    hud_history_.Reset();
    {
      D3D12_RESOURCE_DESC hd = d;
      hd.Format = DXGI_FORMAT_R32_FLOAT;
      hd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &hd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                     nullptr, IID_PPV_ARGS(&hud_history_))))
        hud_history_->SetName(L"MFG Unlock Frame Warp HUD a frame ago");
    }
    scene_.Reset();
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&scene_))))
      scene_->SetName(L"MFG Unlock Frame Warp scene under the HUD");
    nowarp_.Reset();
    D3D12_RESOURCE_DESC m = d;
    m.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &m, kRead, nullptr, IID_PPV_ARGS(&nowarp_))))
      nowarp_->SetName(L"MFG Unlock Frame Warp held (near)");
    memory_.Reset();
    {
      D3D12_RESOURCE_DESC md = d;
      md.Format = DXGI_FORMAT_R32_FLOAT;
      md.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      if (SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                     nullptr, IID_PPV_ARGS(&memory_))))
        memory_->SetName(L"MFG Unlock Frame Warp what moved with the camera");
    }
    ResetBackground();
    {
      D3D12_RESOURCE_DESC cd = d;  // the picture's format, as output_ (a UAV of it works)
      D3D12_RESOURCE_DESC zd = d;
      zd.Format = DXGI_FORMAT_R32_FLOAT;
      bool made = true;
      for (int i = 0; i < 2 && made; ++i) {
        made = SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &cd, kRead, nullptr,
                                                          IID_PPV_ARGS(&bg_colour_[i]))) &&
               SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &zd, kRead, nullptr,
                                                          IID_PPV_ARGS(&bg_depth_[i])));
        if (made) {
          bg_colour_[i]->SetName(L"MFG Unlock Frame Warp scene kept behind what is held");
          bg_depth_[i]->SetName(L"MFG Unlock Frame Warp depth kept behind what is held");
        }
      }
      if (!made) ResetBackground();
    }
    colour_->SetName(L"MFG Unlock Frame Warp picture");
    output_->SetName(L"MFG Unlock Frame Warp output");
    picture_ = bd;
    return true;
  }

  // Where the settings go: MFG Unlock's own block, or the driver's NGX's.
  NVSDK_NGX_Parameter* P() { return &params_; }
  void ReleaseFeature() {
    if (feature_ == nullptr) return;
    release_(release_fn_, feature_);
    feature_ = nullptr;
    width_ = height_ = 0;
  }

  void Subrect(const char* key, uint32_t w, uint32_t h) {
    char name[96];
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
    P()->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
    P()->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Width", key);
    P()->Set(name, w);
    std::snprintf(name, sizeof(name), "%s.Subrect.Height", key);
    P()->Set(name, h);
  }
  static void Barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to || r == nullptr) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition.pResource = r;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    l->ResourceBarrier(1, &b);
  }
  // Until every warp sent has run (before a resource they use is let go).
  void WaitIdleAll() {
    if (!fence_ || fence_->GetCompletedValue() >= fence_value_) return;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event != nullptr && SUCCEEDED(fence_->SetEventOnCompletion(fence_value_, event))) WaitForSingleObject(event, 2000);
    if (event != nullptr) CloseHandle(event);
  }
  void WaitIdle(ID3D12CommandQueue* queue) {
    if (!fence_ || queue == nullptr) return;
    const uint64_t value = ++fence_value_;
    if (queue != nullptr) queue->Signal(fence_.Get(), value);
    if (fence_->GetCompletedValue() >= value) return;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event != nullptr && SUCCEEDED(fence_->SetEventOnCompletion(value, event))) WaitForSingleObject(event, 2000);
    if (event != nullptr) CloseHandle(event);
  }

  std::mutex lock_;
  State state_ = State::kOff;
  bool located_ = false, format_said_ = false;
  std::wstring path_, shim_;
  std::string version_, why_;
  ShimCreate create_ = nullptr;
  ShimEvaluate evaluate_ = nullptr;
  ShimRelease release_ = nullptr;
  void *create_fn_ = nullptr, *evaluate_fn_ = nullptr, *release_fn_ = nullptr;
  Microsoft::WRL::ComPtr<ID3D12Device> device_;
  Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
  Microsoft::WRL::ComPtr<ID3D12Resource> colour_, output_;
  D3D12_RESOURCE_DESC picture_{};
  Slot slots_[kSlots];
  uint64_t fence_value_ = 0, next_ = 0;
  uint32_t width_ = 0, height_ = 0, frame_id_ = 0;
  NVSDK_NGX_Handle* feature_ = nullptr;
  mfgunlock::nr::Parameters params_;
  HMODULE snippet_ = nullptr;
  void* shutdown1_fn_ = nullptr;
  ShimShutdownDevice shutdown_device_ = nullptr;
  float mats_[4][16] = {};
  std::atomic<uint64_t> warps_{0}, busy_{0}, found_{0}, reused_{0};
  // The HUD found from the game's picture without it (HudMask).
  Microsoft::WRL::ComPtr<ID3D12Resource> ui_, scene_, nowarp_, mask_counter_, mask_readback_;
  // 1.13.0: what moved with the camera, remembered (Hold; R32_FLOAT, always a UAV).
  Microsoft::WRL::ComPtr<ID3D12Resource> memory_;
  // 1.13.0: the scene kept behind what is held, two of each (KeepBackground writes one from the other; kRead between
  // uses): the picture's format, and its depth (R32_FLOAT, -1 where nothing is kept). bg_cur_ is the newest, for the
  // depth's frame bg_frame_.
  Microsoft::WRL::ComPtr<ID3D12Resource> bg_colour_[2], bg_depth_[2];
  Microsoft::WRL::ComPtr<ID3D12RootSignature> bg_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> bg_pipeline_;
  int bg_cur_ = 0;
  uint32_t bg_frame_ = 0;
  bool bg_valid_ = false, bg_ready_ = false;
  std::atomic<uint64_t> by_colour_{0}, bg_used_{0};
  void ResetBackground() {
    for (int i = 0; i < 2; ++i) {
      bg_colour_[i].Reset();
      bg_depth_[i].Reset();
    }
    bg_valid_ = bg_ready_ = false;
  }
  Microsoft::WRL::ComPtr<ID3D12RootSignature> hold_root_, debug_root_, edge_root_;
  Microsoft::WRL::ComPtr<ID3D12Resource> hud_history_;
  Microsoft::WRL::ComPtr<ID3D12RootSignature> depth_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> depth_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12Resource> depth_float_;  // a depth of 24 bits as R32_FLOAT (kRead between uses)
  Microsoft::WRL::ComPtr<ID3D12RootSignature> layer_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> layer_pipeline_;
  // The weapon's layer: the picture to warp without it, and the layer over the warp with it (kRead between uses).
  Microsoft::WRL::ComPtr<ID3D12Resource> layer_scene_, layer_ui_;
  std::atomic<uint64_t> layered_{0};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> edge_pipeline_;
  std::atomic<uint64_t> edges_newer_{0}, edges_older_{0}, holes_{0};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> hold_pipeline_, debug_pipeline_;
  uint64_t hold_samples_ = 0;
  std::atomic<uint32_t> held_permille_{0};
  std::atomic<uint64_t> no_hud_{0};
  Microsoft::WRL::ComPtr<ID3D12RootSignature> compose_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> compose_pipeline_;
  std::atomic<uint64_t> composed_{0};
  Microsoft::WRL::ComPtr<ID3D12RootSignature> mask_root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> mask_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mask_heap_;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> list2_;
  const volatile uint32_t* mask_counts_ = nullptr;
  UINT mask_increment_ = 0;
  uint64_t mask_tick_ = 0, mask_samples_ = 0;
  int strikes_ = 0;
  bool mask_off_ = false;
  std::atomic<uint32_t> share_permille_{0};
  std::atomic<const char*> step_{""};
};

}  // namespace mfgunlock::framewarp::runtime
