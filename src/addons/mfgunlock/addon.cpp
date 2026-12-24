/*
 * RenoDX MFG Unlock
 * SPDX-License-Identifier: MIT
 *
 * Makes DLSS multi-frame generation (3x and above) available on Ada (RTX 40),
 * which NVIDIA ships gated to Blackwell (RTX 50) only -- and corrects the
 * interpolation so the extra frames carry new motion instead of repeats.
 *
 * Nothing on disk is modified. Every patch is applied to the mapped image and
 * reverted on unload.
 *
 * ---------------------------------------------------------------------------
 * LAYOUT
 *
 *   this file      config, ReShade events, and the fallback parameter override
 *   addon_provider.inl
 *                  arch gates, midpoint and kernel patches of the provider
 *   addon_streamline.inl
 *                  flip metering and the plugin's frame ceiling
 *   addon_discovery.inl
 *                  the bounded discovery worker
 *   addon_latency.inl
 *                  DXGI/Reflex latency policy and the Latency Guard
 *   addon_overlay.inl
 *                  the DLSS-G panel and the diagnostics report
 *                  (addon_*.inl are fragments of this file, included in its
 *                  namespace)
 *   midpoint.hpp   the temporal fix -- fatbin/PTX rewrite
 *   framecount.hpp forcing numFramesToGenerate through slDLSSGSetOptions
 *   loadhook.hpp   catching the snippet as it is mapped
 *   ngx_hook.hpp   thread-safe Detours installer
 *
 * Each of those carries its own commentary. What follows is this file only.
 *
 * ---------------------------------------------------------------------------
 * HOW THE CAPABILITY IS DECIDED -- three gates, outermost first
 *
 * 1. Which GPUs the snippet claims at all. nvngx_dlssg.dll exports
 *
 *        NVSDK_NGX_GetGPUArchitecture:   mov eax, 0x190   ; Ada
 *                                        ret
 *
 *    a hardcoded minimum architecture that NGX reads before anything else. It
 *    matches each snippet's published hardware requirement exactly --
 *    nvngx_dlss 0x160 (Turing), nvngx_dlssg 0x190 (Ada), nvngx_dlssnr 0x1b0
 *    (Blackwell). A 40-series card already clears this one, so it is left
 *    alone; it is documented because it is the first thing to read when a
 *    feature is missing *entirely* rather than merely limited.
 *
 * 2. How many frames the snippet advertises, in
 *    DLSSGInstanceManager::PopulateParameters:
 *
 *        cmp ebp, 0x1b0        ; NVAPI arch id, 0x1b0 == GB20x (RTX 50)
 *        jl  <not supported>   ; anything below -->
 *        mov edi, 5            ;   Blackwell: max frame count 5
 *        ...
 *        <not supported>: mov edi, 1
 *        ... Set("DLSSG.MultiFrameCountMax", edi)
 *
 * 3. A second compare against the same constant, feeding a runtime capability
 *    flag that drives generation itself:
 *
 *        cmp   eax, 0x1b0
 *        setae al
 *        mov   byte ptr [rdi+0x28], al
 *
 *    Patching (2) without (3) is the worst of both: the options appear, the
 *    runtime accepts the request, and the game renders black.
 *
 * So this addon rewrites 0x1b0 -> 0x190 at every *compare*, in both encodings
 * (3D imm32 and 81 /7 imm32), and deliberately leaves `mov r32, 0x1b0` alone --
 * that is the arch-id lookup table, not a gate.
 *
 * ---------------------------------------------------------------------------
 * WHY THE MAPPED IMAGE AND NEVER THE FILE
 *
 * NGX verifies the snippet's Authenticode signature when it LOADS it, so the
 * same bytes changed on disk make frame generation disappear altogether. The
 * mapped copy is never re-checked.
 *
 * ---------------------------------------------------------------------------
 * THE PARAMETER OVERRIDE (kept, but not what does the work)
 *
 * NVSDK_NGX_*_GetParameters / GetCapabilityParameters are also hooked, and slot
 * 11 of the returned object's vtable -- Get(const char*, unsigned int*) -- is
 * replaced so "DLSSG.MultiFrameCountMax" can be answered directly.
 * NVSDK_NGX_Parameter declares 8 Set overloads before its 8 Get overloads,
 * which is where that slot number comes from.
 *
 * This was the original approach, and it does not work with Streamline:
 * sl.dlss_g builds its own NVSDK_NGX_Parameter rather than passing NGX's along,
 * so the patch arms and never fires. It is kept because it costs nothing and is
 * the only lever for an NGX consumer that is not Streamline. The arch gates
 * above are what actually does the job in every game tested.
 *
 * ---------------------------------------------------------------------------
 * PACING
 *
 * Current Streamline runtimes provide working native pacing on Ada after the
 * capability gates are opened. A separate legacy software-flip fallback is
 * retained only for integrations that freeze at 3x+; it is opt-in and derives
 * the provider field's offset and polarity at runtime because both move
 * between plugin builds.
 *
 * None of this makes multi-frame generation correct by NVIDIA's standards on
 * hardware they did not ship it for. It makes it run, and midpoint.hpp makes it
 * look right; the rest is judged by eye.
 */

#include "binary_patch.hpp"
#include "backend_selection.hpp"
#include "panel_ui.hpp"
#include "panel_backdrop_cs.h"  // 1.12.2 (item 4): the floating panel's HDR blur pass (tests/CMakeLists.txt)
#include "panel_compose_cs.h"  // 1.12.2 (item 4): the Direct2D panel composed for HDR
#include "xemfg/backend_api.hpp"
#ifdef MFGUNLOCK_NATIVE_XEMFG
#include "xemfg/native_bridge.hpp"
#include "xemfg/nr_bridge.hpp"  // 1.12.1 (D3)
#ifdef MFGUNLOCK_XEMFG_VULKAN
#include "xemfg/native_vulkan.hpp"
#endif
#include "xemfg/dependency_manager.hpp"
#include "dlssg_display.hpp"
#include "dlssg_latency.hpp"
#endif

#define ImTextureID ImU64

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <nvsdk_ngx.h>
#include "xmx_hook.hpp"
#include "preada_admission.hpp"
#include "swapchain_format_guard.hpp"
#include "drs_override.hpp"
#include "live_settings.hpp"  // 2.0.0
#include "layer_view.hpp"     // 2.0.0
#if defined(MFGUNLOCK_NATIVE_XEMFG)
#include "xemfg/vendor/dlssg/dynamic_max_live.h"
#include "xemfg/vendor/dlssg/preset_reader.h"
#endif
#include "drs_report.hpp"
#include "advanced_settings.hpp"
#include "streamline_log.hpp"
#include "crash_record.hpp"
#include "vram_timeline.hpp"
#include "vram_trace.hpp"
#include "sl_host.hpp"
#if defined(MFGUNLOCK_NATIVE_XEMFG)
#include "scene_feed/feed_host.hpp"        // 2.0.0
#include "feed_panel.hpp"
#include "xemfg/native_scene_feed.hpp"
#include "./ngx11_hooks.hpp"  // 2.0.0
#endif
#include "fg_conflicts.hpp"  // 1.12.2 (item 5)
#include "streamline_location.hpp"
#include "standalone_install.hpp"  // 1.12.2 (item 4, stage 3)
#include "hud_capture.hpp"
#ifdef MFGUNLOCK_DWUI
#include "dwui/dwui.hpp"  // 1.12.2 (item 4): the floating window's Direct2D renderer
#endif
#include "nvapi_reflex_guard.hpp"
#include "session_exit.hpp"
#include "perf_stats.hpp"
#include "game_process.hpp"  // whose window the shortcuts answer to
#include "foreign_hooks.hpp"
#include "nr_runtime.hpp"
#include "nr_vulkan.hpp"  // 1.12.0 (DLSS 5, phase E)

#include <deps/imgui/imgui.h>
#include <include/reshade.hpp>

#include "./framecount.hpp"
#include "./loadhook.hpp"
#include "./midpoint.hpp"
#include "./nvapi_status.hpp"
#include "./ngx_hook.hpp"
#include "./process_exit.h"  // 2.0.0
#include "./ngx_param_vtable.hpp"
#include "./module_scan.hpp"
#include "./cuda_temporal.hpp"
#include "./quality_build_policy.hpp"
#include "./pacing_policy.hpp"
#include "./thin_geometry.hpp"
#include "./validation_status.hpp"
#include "./blackwell.hpp"
#include "./gpu_arch.hpp"
#include "./fg_chain.hpp"
#include <deque>
#include "./frame_warp_input.hpp"    // 1.13.0 (Frame Warp)
#include "./frame_warp_runtime.hpp"  // 1.13.0 (Frame Warp)

// The addon_*.inl fragments below are parts of this file (plan 6.2-6.6).
#define MFGUNLOCK_ADDON_FRAGMENTS

namespace {

constexpr const char* kConfigSection = "RenoDX.MFGUnlock";
constexpr const char* kParamName = "DLSSG.MultiFrameCountMax";

constexpr unsigned int kMinCount = 2;
constexpr unsigned int kMaxCount = 5;

std::atomic_bool g_enabled{true};
std::atomic_bool g_quality_refinement{false};
std::atomic_bool g_configured_quality_refinement{false};
// Single user-facing switch for the coordinated quality path. New installs use
// the validated unified profile, while LoadConfig still honors an explicit
// saved opt-out from existing users.
std::atomic_bool g_adaptive_quality{true};
std::atomic_bool g_configured_adaptive_quality{true};
std::atomic<unsigned int> g_adaptive_quality_profile{
    static_cast<unsigned int>(mfgunlock::adaptivequality::kDefaultProfile)};
std::atomic<unsigned int> g_configured_adaptive_quality_profile{
    static_cast<unsigned int>(mfgunlock::adaptivequality::kDefaultProfile)};
std::atomic_bool g_adaptive_quality_v3_photometric{true};
std::atomic_bool g_configured_adaptive_quality_v3_photometric{true};
std::atomic_bool g_adaptive_quality_v3_directional_border{true};
std::atomic_bool g_configured_adaptive_quality_v3_directional_border{true};
std::atomic_bool g_adaptive_quality_v3_oriented_geometry{true};
std::atomic_bool g_configured_adaptive_quality_v3_oriented_geometry{true};
std::atomic<unsigned int> g_adaptive_quality_v3_stability_mode{
    mfgunlock::qualitybuild::StabilityMode(static_cast<unsigned int>(
        mfgunlock::cudatemporal::StabilityMode::kTemporal))};
std::atomic<unsigned int> g_configured_adaptive_quality_v3_stability_mode{
    mfgunlock::qualitybuild::StabilityMode(static_cast<unsigned int>(
        mfgunlock::cudatemporal::StabilityMode::kTemporal))};
std::atomic<unsigned int> g_adaptive_quality_v3_inpaint_mode{
    mfgunlock::qualitybuild::InpaintMode(static_cast<unsigned int>(
        mfgunlock::cudatemporal::kDefaultInpaintMode))};
std::atomic<unsigned int> g_configured_adaptive_quality_v3_inpaint_mode{
    mfgunlock::qualitybuild::InpaintMode(static_cast<unsigned int>(
        mfgunlock::cudatemporal::kDefaultInpaintMode))};
std::atomic<unsigned int> g_source_cap_config_origin{
    static_cast<unsigned int>(
        mfgunlock::pacing::SourceCapConfigOrigin::kNone)};
// Research-only attenuation of the refinement's extra blend weight near the
// screen boundary. Never changes the provider's native candidate weight.
std::atomic_bool g_border_confidence{false};
std::atomic_bool g_configured_border_confidence{false};
std::atomic_bool g_geometry_confidence_v2{false};
std::atomic_bool g_configured_geometry_confidence_v2{false};
std::atomic_bool g_configured_enabled{true};
std::atomic<unsigned int> g_max_count{4};
std::atomic_bool g_force_flip_meter_off{false};
std::atomic_bool g_configured_force_flip_meter_off{false};
std::atomic_bool g_temporal_fix{true};
std::atomic_bool g_configured_temporal_fix{true};
std::atomic_bool g_blackwell_framework_kernels{true};
std::atomic_bool g_configured_blackwell_framework_kernels{true};
// The two complementary thin-geometry mechanisms are the experimental quality
// default. Persisted user choices still take precedence over these defaults.
std::atomic_bool g_thin_geometry_validated_warp_blend{true};
// 1.7 (plan C.4): apply the validated warp blend on RTX 50 by rewriting the
// provider's sm_120 PTX. Off until RTX 50 field testing confirms it.
std::atomic_bool g_rtx50_quality_fixes{false};
std::atomic_bool g_configured_thin_geometry_validated_warp_blend{true};
std::atomic_bool g_thin_geometry_previous_scatter{false};
std::atomic_bool g_configured_thin_geometry_previous_scatter{false};
// The independently developed intermediate-scatter variant remains paired with
// validated warp blend by default; either mechanism can still be tested alone.
std::atomic_bool g_thin_geometry_intermediate_scatter{true};
std::atomic_bool g_configured_thin_geometry_intermediate_scatter{true};
// Optional replacement for unconditional intermediate retention. It conditions
// only our additional relaxation on a local same-depth, motion-coherent cluster
// and otherwise returns to the provider's native rejection behavior.
// Fresh configurations use the recommended Balanced mode. LoadConfig preserves
// every valid current or legacy selection, including an explicitly saved Off.
std::atomic<unsigned int> g_silhouette_guard_mode{
    static_cast<unsigned int>(
        mfgunlock::blackwell::SilhouetteGuardMode::Balanced)};
std::atomic<unsigned int> g_configured_silhouette_guard_mode{
    static_cast<unsigned int>(
        mfgunlock::blackwell::SilhouetteGuardMode::Balanced)};
// Raising the plugin's own clamp broke GTA V Enhanced -- its 2.9.1.0 plugin was
// only ever shipped bounded at 3, and lifting that is not the same as it being
// able to cope. Off by default; updating the plugin is the sound fix.
std::atomic_bool g_raise_ceiling{false};
std::atomic<unsigned int> g_configured_runtime_selection_mode{
    static_cast<unsigned int>(
        mfgunlock::framecount::RuntimeSelectionMode::kGameDefault)};

enum class DetectedRenderApi : unsigned int {
  kUnknown,
  kD3D11,
  kD3D12,
  kVulkan,
  kOther,
};

std::atomic<DetectedRenderApi> g_render_api{DetectedRenderApi::kUnknown};
std::atomic<reshade::api::swapchain*> g_primary_swapchain{nullptr};
std::atomic<uint64_t> g_primary_swapchain_area{0};
std::atomic_bool g_latency_guard_dxgi_observed{false};
std::atomic_bool g_latency_guard_waitable_swapchain{false};
std::atomic<unsigned int> g_latency_guard_dxgi_max_latency{0};
struct ReflexWaitableSwapchainControl {
  SRWLOCK lock = SRWLOCK_INIT;
  reshade::api::swapchain* owner = nullptr;
  uint64_t generation = 1;
  UINT native_maximum_latency = 0;
  bool maximum_latency_forced = false;
  bool fallback_latched = false;
  bool last_requested = false;
};
ReflexWaitableSwapchainControl g_reflex_waitable;
// Published only after the owner has been retired and request bookkeeping
// returned to native. Native waitable state alone does not prove retirement.
std::atomic_bool g_reflex_waitable_idle{true};
std::atomic<unsigned long long> g_vram_ui_heartbeat_ms{0};
std::atomic_bool g_vram_capture_owned{false};
std::atomic_bool g_vram_dxgi_seen{false};
std::atomic<uint64_t> g_vram_local_usage{0};
std::atomic<uint64_t> g_vram_local_budget{0};
std::atomic<uint64_t> g_vram_local_available{0};
std::atomic<uint64_t> g_vram_nonlocal_usage{0};
std::atomic<uint64_t> g_vram_nonlocal_budget{0};
std::atomic<unsigned int> g_vram_swapchain_buffers{0};
HMODULE g_self_module = nullptr;
bool g_is_star_wars_outlaws = false;
bool g_is_monster_hunter_wilds = false;
std::atomic_bool g_monster_hunter_restart_notice_pending{false};
constexpr int kMonsterHunterRestartNoticeRevision = 1;

void ClearDxgiDiagnostics() {
  g_latency_guard_dxgi_observed.store(false, std::memory_order_release);
  g_latency_guard_waitable_swapchain.store(false, std::memory_order_relaxed);
  g_latency_guard_dxgi_max_latency.store(0, std::memory_order_relaxed);
  g_vram_dxgi_seen.store(false, std::memory_order_release);
  g_vram_local_usage.store(0, std::memory_order_relaxed);
  g_vram_local_budget.store(0, std::memory_order_relaxed);
  g_vram_local_available.store(0, std::memory_order_relaxed);
  g_vram_nonlocal_usage.store(0, std::memory_order_relaxed);
  g_vram_nonlocal_budget.store(0, std::memory_order_relaxed);
  g_vram_swapchain_buffers.store(0, std::memory_order_relaxed);
}

bool CurrentProcessNameIs(const wchar_t* expected) {
  if (expected == nullptr || expected[0] == L'\0') return false;
  wchar_t process_path[MAX_PATH] = {};
  const DWORD length = GetModuleFileNameW(nullptr, process_path, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) return false;
  const wchar_t* basename = std::wcsrchr(process_path, L'\\');
  return _wcsicmp(basename != nullptr ? basename + 1 : process_path,
                  expected) == 0;
}

std::string SelfModuleFileName() {
  std::vector<char> path(32768);
  const DWORD length = GetModuleFileNameA(
      g_self_module, path.data(), static_cast<DWORD>(path.size()));
  if (length == 0 || length >= path.size()) return "renodx-mfgunlock.addon64";
  const char* slash = std::strrchr(path.data(), '\\');
  const char* forward = std::strrchr(path.data(), '/');
  const char* name = slash == nullptr ? forward
                                     : (forward == nullptr || slash > forward ? slash
                                                                              : forward);
  return name == nullptr ? std::string(path.data()) : std::string(name + 1);
}

std::vector<std::string> ReadConfigArray(const char* section, const char* key) {
  size_t size = 0;
  if (!reshade::get_config_value(nullptr, section, key, nullptr, &size) ||
      size == 0) {
    return {};
  }
  std::string raw(size, '\0');
  if (!reshade::get_config_value(nullptr, section, key, raw.data(), &size)) {
    return {};
  }
  std::vector<std::string> values;
  for (size_t offset = 0; offset < raw.size();) {
    const char* entry = raw.c_str() + offset;
    const size_t length = std::strlen(entry);
    if (length == 0) break;
    values.emplace_back(entry);
    offset += length + 1;
  }
  return values;
}

// 1.13.0: the standalone loads its embedded add-on in its own DllMain when [MFGUNLOCK] EarlyLoad=1 is in its
// ini (MFGUnlock-Core.ini, standalone_main.cpp). A LoadFromDllMain entry there named a file beside the game,
// not the embedded add-on: the core loaded it at start, a stale copy with error 126 (Monster Hunter Wilds on an
// RTX 2070, 2026-12-14), while the embedded one still came at device creation, after the game's slInit.
bool InStandalone() { return mfgunlock::standalone::IsCoreModule(reshade::internal::get_reshade_module_handle()); }

bool HasEarlyLoadEntry() {
  if (InStandalone()) {
    int early = 0;
    reshade::get_config_value(nullptr, "MFGUNLOCK", "EarlyLoad", early);
    return early != 0;
  }
  const std::string self = SelfModuleFileName();
  for (const auto& entry : ReadConfigArray("ADDON", "LoadFromDllMain")) {
    const char* slash = std::strrchr(entry.c_str(), '\\');
    const char* forward = std::strrchr(entry.c_str(), '/');
    const char* name = slash == nullptr ? forward
                                       : (forward == nullptr || slash > forward ? slash
                                                                                : forward);
    if (_stricmp(name == nullptr ? entry.c_str() : name + 1, self.c_str()) == 0)
      return true;
  }
  return false;
}

bool EnsureEarlyLoadEntry() {
  if (HasEarlyLoadEntry()) return true;
  if (InStandalone()) {
    reshade::set_config_value(nullptr, "MFGUNLOCK", "EarlyLoad", 1);
    return HasEarlyLoadEntry();
  }
  auto values = ReadConfigArray("ADDON", "LoadFromDllMain");
  values.push_back(SelfModuleFileName());
  std::string serialized;
  for (const auto& value : values) {
    serialized.append(value);
    serialized.push_back('\0');
  }
  reshade::set_config_value(nullptr, "ADDON", "LoadFromDllMain",
                            serialized.c_str(), serialized.size());
  return HasEarlyLoadEntry();
}

// 1.9.0: RTX 20/30 need the addon loaded before the game calls slInit, so it
// adds itself to LoadFromDllMain once, at start, when ReShade.ini beside
// ReShade's module exists and can be written. [DLSSG] AutoEarlyLoad=0 in
// MFGAdaUnlock.ini turns this off; the panel button stays.
enum class AutoEarlyLoad : int { kNotNeeded = 0, kAdded = 1, kNotWritable = 2, kTurnedOff = 3 };
std::atomic<int> g_auto_early_load{0};
bool ReShadeIniWritable() {
  const HMODULE reshade_module = reshade::internal::get_reshade_module_handle();
  wchar_t path[MAX_PATH]{};
  const DWORD length = reshade_module ? GetModuleFileNameW(reshade_module, path, MAX_PATH) : 0;
  if (length == 0 || length >= MAX_PATH) return false;
  const auto ini = std::filesystem::path(path).parent_path() / L"ReShade.ini";
  // 1.9.0 field fix: opening the file for writing failed on an RTX 3080 while
  // ReShade itself saved it a moment later (the panel button). ReShade writes
  // the file, so only what would stop it is checked: present, not read-only.
  const DWORD attributes = GetFileAttributesW(ini.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
    const DWORD error = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
    reshade::log::message(reshade::log::level::warning,
        ("mfgunlock: ReShade.ini next to ReShade is " +
         std::string(attributes == INVALID_FILE_ATTRIBUTES ? "not readable (error " + std::to_string(error) + ")"
                                                           : "read-only") +
         "; automatic early loading skipped.").c_str());
    return false;
  }
  return true;
}
void TryAutoEarlyLoad() {
  if (!mfgunlock::xmx::preada::Admitted() || HasEarlyLoadEntry()) return;
  if (GetPrivateProfileIntW(L"DLSSG", L"AutoEarlyLoad", 1,
                            (mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini").c_str()) == 0) {
    g_auto_early_load.store(static_cast<int>(AutoEarlyLoad::kTurnedOff), std::memory_order_release);
    reshade::log::message(reshade::log::level::warning,
        "mfgunlock: RTX 20/30 without ADDON.LoadFromDllMain (automatic early loading is off in MFGAdaUnlock.ini); games that call slInit before normal addon loading keep DLSS Frame Generation locked.");
    return;
  }
  // 1.13.0: the standalone has no ReShade.ini: its own ini (MFGUnlock-Core.ini) asks it to load early.
  if (InStandalone() && EnsureEarlyLoadEntry()) {
    g_auto_early_load.store(static_cast<int>(AutoEarlyLoad::kAdded), std::memory_order_release);
    reshade::log::message(reshade::log::level::info,
        "mfgunlock: RTX 20/30 in the standalone: set [MFGUNLOCK] EarlyLoad=1 in MFGUnlock-Core.ini, so the add-on loads before the game starts Streamline. It applies from the next start. [DLSSG] AutoEarlyLoad=0 in MFGAdaUnlock.ini turns this off.");
    return;
  }
  if (!InStandalone() && ReShadeIniWritable() && EnsureEarlyLoadEntry()) {
    g_auto_early_load.store(static_cast<int>(AutoEarlyLoad::kAdded), std::memory_order_release);
    reshade::log::message(reshade::log::level::info,
        ("mfgunlock: RTX 20/30: added " + SelfModuleFileName() +
         " to ADDON.LoadFromDllMain in ReShade.ini, so it loads before the game starts Streamline. It applies from the next start. [DLSSG] AutoEarlyLoad=0 in MFGAdaUnlock.ini turns this off.").c_str());
    return;
  }
  g_auto_early_load.store(static_cast<int>(AutoEarlyLoad::kNotWritable), std::memory_order_release);
  reshade::log::message(reshade::log::level::warning,
      "mfgunlock: RTX 20/30 without ADDON.LoadFromDllMain, and ReShade.ini could not be updated; games that call slInit before normal addon loading keep DLSS Frame Generation locked. Use the overlay button or add the addon manually, then restart.");
}

// 1.9.0: two MFG Unlock files side by side both load and fight over the same
// hooks, and a LoadFromDllMain entry naming a file that is not this one never
// loads early. Only *.addon64 files with "mfgunlock" in the name, in this
// addon's folder; only while the panel is open, at most every 10 s.
struct AddonCopies {
  std::vector<std::string> others;       // other mfgunlock*.addon64 beside this one
  std::vector<std::string> stale_early;  // LoadFromDllMain entries for another mfgunlock file
};
AddonCopies CheckAddonCopies() {
  static AddonCopies cached;
  static uint64_t last_ms = 0;
  const uint64_t now = GetTickCount64();
  if (last_ms != 0 && now - last_ms < 10000) return cached;
  last_ms = now;
  AddonCopies result;
  const std::string self = SelfModuleFileName();
  wchar_t path[MAX_PATH]{};
  const DWORD length = GetModuleFileNameW(g_self_module, path, MAX_PATH);
  if (length != 0 && length < MAX_PATH) {
    std::error_code error;
    const auto folder = std::filesystem::path(path).parent_path();
    for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
      if (!it->is_regular_file(error)) continue;
      std::string name = it->path().filename().string();
      std::string lower = name;
      for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (lower.size() < 8 || lower.compare(lower.size() - 8, 8, ".addon64") != 0) continue;
      if (lower.find("mfgunlock") == std::string::npos || _stricmp(name.c_str(), self.c_str()) == 0) continue;
      result.others.push_back(name);
    }
  }
  for (const auto& entry : ReadConfigArray("ADDON", "LoadFromDllMain")) {
    const char* slash = std::strrchr(entry.c_str(), '\\');
    const char* forward = std::strrchr(entry.c_str(), '/');
    const char* name = slash == nullptr ? forward : (forward == nullptr || slash > forward ? slash : forward);
    std::string base = name == nullptr ? entry : std::string(name + 1);
    std::string lower = base;
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower.find("mfgunlock") != std::string::npos && _stricmp(base.c_str(), self.c_str()) != 0)
      result.stale_early.push_back(base);
  }
  cached = result;
  return result;
}

const char* RenderApiName(DetectedRenderApi api) {
  switch (api) {
    case DetectedRenderApi::kD3D11:
      return "Direct3D 11";
    case DetectedRenderApi::kD3D12:
      return "Direct3D 12";
    case DetectedRenderApi::kVulkan:
      return "Vulkan";
    case DetectedRenderApi::kOther:
      return "unsupported/other";
    default:
      return "not detected yet";
  }
}

// The ReShade device API, as the addon classifies it.
DetectedRenderApi RenderApiOf(reshade::api::device* device) {
  switch (device->get_api()) {
    case reshade::api::device_api::d3d11: return DetectedRenderApi::kD3D11;
    case reshade::api::device_api::d3d12: return DetectedRenderApi::kD3D12;
    case reshade::api::device_api::vulkan: return DetectedRenderApi::kVulkan;
    default: return DetectedRenderApi::kOther;
  }
}

// Tells the Dynamic MFG policy which API presents: D3D12, Vulkan, or one of
// the three it supports at all.
void NotifyDynamicApi(DetectedRenderApi api) {
  mfgunlock::framecount::NotifyDynamicD3D12(
      api == DetectedRenderApi::kD3D12, api == DetectedRenderApi::kVulkan,
      api == DetectedRenderApi::kD3D11 || api == DetectedRenderApi::kD3D12 ||
          api == DetectedRenderApi::kVulkan);
}

// The device API of a new primary swapchain. DXGI diagnostics apply only to
// D3D11 and D3D12.
void ObservePrimaryApi(reshade::api::device* device) {
  const DetectedRenderApi detected = RenderApiOf(device);
  g_render_api.store(detected, std::memory_order_relaxed);
  if (detected != DetectedRenderApi::kD3D11 &&
      detected != DetectedRenderApi::kD3D12)
    ClearDxgiDiagnostics();
  NotifyDynamicApi(detected);
}

bool IsHdrColorSpace(reshade::api::color_space color_space) {
  return color_space == reshade::api::color_space::scrgb ||
         color_space == reshade::api::color_space::hdr10_pq ||
         color_space == reshade::api::color_space::hdr10_hlg;
}

// Our own image. Both marker scans look for strings that are, necessarily,
// string literals inside this very DLL -- so without excluding ourselves the
// scan happily identifies the addon as the DLSS-G plugin and then fails to
// make sense of it. Harmless where the real plugin is enumerated first;
// fatal where it is not loaded at all.

mfgunlock::ngxparam::VTablePatch g_vtable_patch;
// 1.10.0 (plan 1.2): the int slot too, for the capability answers below.
mfgunlock::ngxparam::VTablePatch g_vtable_patch_int;

// 1.10.0 (plan 1.2): the capability answers NVIDIA's plugin reads about
// frame generation (strings in sl.dlss_g 2.14.16: "NGX indicates DLSS-G is
// not available - DLSS-G cannot run"), once each in the log and kept for the
// support report. Nothing is changed here.
constexpr const char* kCapabilityNames[] = {
    "FrameGeneration.Available",           "FrameGeneration.NeedsUpdatedDriver",
    "FrameGeneration.MinDriverVersionMajor", "FrameGeneration.MinDriverVersionMinor",
    "FrameGeneration.FeatureInitResult",    "DLSSG.MultiFrameCountMax"};
std::atomic<int64_t> g_capability_values[std::size(kCapabilityNames)];
std::atomic<unsigned int> g_capability_seen{0};
void ObserveCapability(const char* name, bool failed, int64_t value, NVSDK_NGX_Result result) {
  for (size_t i = 0; i < std::size(kCapabilityNames); ++i) {
    if (std::strcmp(name, kCapabilityNames[i]) != 0) continue;
    g_capability_values[i].store(failed ? -1 : value, std::memory_order_relaxed);
    const unsigned int bit = 1u << i;
    if ((g_capability_seen.fetch_or(bit, std::memory_order_acq_rel) & bit) != 0) return;
    std::stringstream s;
    s << "mfgunlock: NGX capability " << name << " = ";
    if (failed) s << "failure 0x" << std::hex << static_cast<unsigned int>(result) << std::dec;
    else s << value;
    s << '.';
    reshade::log::message(reshade::log::level::info, s.str().c_str());
    return;
  }
}
// For the support report: only the answers seen this session.
std::string CapabilityReport() {
  std::string report;
  const unsigned int seen = g_capability_seen.load(std::memory_order_acquire);
  for (size_t i = 0; i < std::size(kCapabilityNames); ++i) {
    if ((seen & (1u << i)) == 0) continue;
    const int64_t value = g_capability_values[i].load(std::memory_order_relaxed);
    report += std::string("\nngx_") + kCapabilityNames[i] + "=" + (value < 0 ? std::string("failure") : std::to_string(value));
  }
  return report;
}
using GetInt32Fn = NVSDK_NGX_Result (*)(void* self, const char* name, int* out);
std::atomic_bool g_override_reported{false};
std::atomic<unsigned int> g_override_hits{0};
std::atomic<unsigned int> g_runtime_reported_value{0};

using GetUInt32Fn = NVSDK_NGX_Result (*)(void* self, const char* name, unsigned int* out);

bool NgxFailed(NVSDK_NGX_Result result) {
  return (static_cast<unsigned int>(result) & 0xfff00000u) == 0xbad00000u;
}

NVSDK_NGX_Result HookedGetUInt32(void* self, const char* name, unsigned int* out) {
  const auto real = reinterpret_cast<GetUInt32Fn>(g_vtable_patch.original.load(std::memory_order_acquire));
  NVSDK_NGX_Result result = real(self, name, out);

  if (!g_enabled.load(std::memory_order_relaxed)) return result;
  if (name == nullptr || out == nullptr) return result;
  ObserveCapability(name, NgxFailed(result), NgxFailed(result) ? 0 : static_cast<int64_t>(*out), result);
  if (std::strcmp(name, kParamName) != 0) return result;

  const bool failed = NgxFailed(result);
  const unsigned int reported = failed ? 0u : *out;
  const unsigned int want = g_max_count.load(std::memory_order_relaxed);

  g_runtime_reported_value.store(reported, std::memory_order_relaxed);

  // Never lower a value the runtime already offers.
  if (!failed && reported >= want) return result;

  *out = want;
  g_override_hits.fetch_add(1, std::memory_order_relaxed);

  if (!g_override_reported.exchange(true, std::memory_order_relaxed)) {
    std::stringstream s;
    s << "mfgunlock: " << kParamName << " came back as ";
    if (failed) {
      s << "a failure (0x" << std::hex << static_cast<unsigned int>(result) << std::dec << ")";
    } else {
      s << reported;
    }
    s << "; reporting " << want << " instead.";
    reshade::log::message(reshade::log::level::info, s.str().c_str());
  }
  return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result HookedGetInt32(void* self, const char* name, int* out) {
  const auto real = reinterpret_cast<GetInt32Fn>(g_vtable_patch_int.original.load(std::memory_order_acquire));
  const NVSDK_NGX_Result result = real(self, name, out);
  if (name != nullptr && out != nullptr)
    ObserveCapability(name, NgxFailed(result), NgxFailed(result) ? 0 : static_cast<int64_t>(*out), result);
  return result;
}

bool PatchParameterVTable(NVSDK_NGX_Parameter* params) {
  using mfgunlock::ngxparam::PatchResult;
  // 1.10.0: the int slot only observes; its failure is not the override's.
  mfgunlock::ngxparam::Patch(g_vtable_patch_int, params, reinterpret_cast<void*>(&HookedGetInt32),
                             mfgunlock::ngxparam::kGetInt32Slot);
  const auto result = mfgunlock::ngxparam::Patch(
      g_vtable_patch, params, reinterpret_cast<void*>(&HookedGetUInt32));
  if (result == PatchResult::kProtectFailed) {
    reshade::log::message(reshade::log::level::error,
                          "mfgunlock: could not make the NGX parameter vtable writable.");
    return false;
  }
  if (result == PatchResult::kPatched) {
    reshade::log::message(
        reshade::log::level::info,
        "mfgunlock: NGX parameter vtable patched; multi-frame capability override armed.");
  }
  if (result == PatchResult::kForeignHook) {
    static std::atomic_bool warned{false};
    if (!warned.exchange(true, std::memory_order_relaxed))
      reshade::log::message(
          reshade::log::level::warning,
          "mfgunlock: NGX parameter vtable already points to this hook without a recorded original; left unchanged.");
  }
  return result == PatchResult::kPatched || result == PatchResult::kAlreadyPatched;
}

void RestoreParameterVTable() {
  mfgunlock::ngxparam::Restore(g_vtable_patch);
  mfgunlock::ngxparam::Restore(g_vtable_patch_int);
}

#include "./addon_provider.inl"

#include "./addon_live_switch.inl"  // 1.12.2 (item 3)
#if defined(MFGUNLOCK_NATIVE_XEMFG)
#include "./addon_live_settings.inl"  // 2.0.0
#endif

#include "./addon_streamline.inl"

#include "./addon_discovery.inl"

#include "./addon_latency.inl"

// ReShade may unload and reload addons while it probes temporary D3D devices.
// Starting a self-pinned worker from those callbacks keeps the first addon
// instance alive and makes its eventual worker exit unregister the instance
// ReShade adopted. The first real Present happens after that probe cycle. It
// only launches the worker; discovery and patching remain on the worker thread.
std::atomic_bool g_real_present_seen{false};
std::atomic_bool g_resident{false};

// 1.8.3: hooks that cannot be undone (XMX, the NGX preset) are installed only
// by a copy that stays loaded: pinned, and only after a real Present, so
// ReShade's temporary startup copies never install one. False before that.
bool PinResident(const char* when);
bool EnsureResident() {
  if (g_resident.load(std::memory_order_acquire)) return true;
  if (!g_real_present_seen.load(std::memory_order_acquire)) return false;
  return PinResident("after first Present");
}

// 1.8.3: also when the game turns DLSS-G on through Streamline, which ReShade's
// startup copies never see. Ghost of Tsushima does it before its first Present:
// with XMX hooked only at that Present, Streamline 2.4 had already created
// frame generation on NVIDIA's unhooked generator and then presented the real
// frames alone (62 presents per second against 144 in 1.8.2, which hooked at load).
void BeforeFrameGeneration() {
  // 1.10.0 (plan 1.3): when the game first turned frame generation on.
  mfgunlock::xmx::preada::ObserveFrameGenerationOn();
  const bool xmx = mfgunlock::xmx::generator::Enabled();
  // 1.10.0 (plan 1.6): the CreateFeature hook too, before NVIDIA's runtime
  // creates frame generation. A game that turns it on before its first
  // Present (Ghost of Tsushima) otherwise leaves g_create_seen unset, and
  // the RTX 20/30 preparation trusts that flag not to rewrite a live provider.
  if (!xmx && !PresetHookWanted()) return;
  if (!g_resident.load(std::memory_order_acquire) && !PinResident("when the game turned DLSS-G on")) return;
  TryInstallPresetHook();
  if (xmx) mfgunlock::xmx::Release(true);
}

// 1.10.0 (plan 1.3): the game turned frame generation on and NVIDIA's
// runtime never created the feature. Once, as a warning, with the next step.
void WarnCreateMissingOnce() {
  static std::atomic_bool logged{false};
  if (logged.load(std::memory_order_relaxed) || !mfgunlock::xmx::preada::CreateMissing(GetTickCount64())) return;
  if (logged.exchange(true, std::memory_order_relaxed)) return;
  reshade::log::message(reshade::log::level::warning,
      "mfgunlock: the game turned DLSS Frame Generation on 5 s ago and NVIDIA's runtime has not created the feature, so nothing is generated. "
      "Turn on the Streamline log ([DLSSG] StreamlineLog=1), restart, reproduce, and send sl.log with the support files.");
}

// 1.10.0 (plan 1.8): a removed device, checked once a second, so the log
// says so instead of ending in silence, and XMX stops evaluating on it.
void CheckDeviceRemoved(reshade::api::swapchain* swapchain) {
  static ULONGLONG next_ms = 0;
  static std::atomic_bool logged{false};
  const ULONGLONG now = GetTickCount64();
  if (swapchain == nullptr || now < next_ms || logged.load(std::memory_order_relaxed)) return;
  next_ms = now + 1000;
  auto* device = swapchain->get_device();
  if (device == nullptr || device->get_native() == 0) return;
  const auto native = static_cast<uintptr_t>(device->get_native());
  HRESULT reason = S_OK;
  if (device->get_api() == reshade::api::device_api::d3d12)
    reason = reinterpret_cast<ID3D12Device*>(native)->GetDeviceRemovedReason();
  else if (device->get_api() == reshade::api::device_api::d3d11)
    reason = reinterpret_cast<ID3D11Device*>(native)->GetDeviceRemovedReason();
  else
    return;
  if (SUCCEEDED(reason) || logged.exchange(true, std::memory_order_relaxed)) return;
  std::stringstream s;
  s << "mfgunlock: the graphics device was removed (0x" << std::hex << static_cast<unsigned int>(reason) << std::dec
    << "); frame generation stops until the game recreates it. The game's own crash log says why.";
  reshade::log::message(reshade::log::level::warning, s.str().c_str());
  if (mfgunlock::xmx::generator::Enabled()) mfgunlock::xmx::generator::Fail("the graphics device was removed");
}

bool PinResident(const char* when) {
  HMODULE held = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&EnsureResident), &held)) {
    static std::atomic_bool warned{false};
    if (!warned.exchange(true, std::memory_order_relaxed))
      reshade::log::message(reshade::log::level::warning,
          "mfgunlock: could not keep the add-on loaded; XMX and the DLSS preset hook stay off.");
    return false;
  }
  // 1.11.0 (S1): a resident copy; its TerminateProcess hook marks a normal exit.
  mfgunlock::sessionexit::InstallTerminateHook();
  if (!g_resident.exchange(true, std::memory_order_acq_rel))
    reshade::log::message(reshade::log::level::info,
#if defined(MFGUNLOCK_ENGINEERING_EXPERIMENTAL)
        (std::string("mfgunlock: engineering session is process-resident ") + when + "; restart required, hot reload disabled.").c_str());
#else
        (std::string("mfgunlock: process-resident ") + when + "; restart required, hot reload disabled.").c_str());
#endif
  return true;
}

#if defined(MFGUNLOCK_NATIVE_XEMFG) && defined(MFGUNLOCK_XEMFG_VULKAN)
// 1.10.0 (plan XMX/Vulkan/VRAM, item 3): XMX on Vulkan with the DLSS-G backend (native_vulkan.hpp). ReShade's
// create_device for Vulkan comes before vkCreateInstance: the vulkan-1 hooks and the provider mode go in there.
bool OnCreateDeviceXmxVulkan(reshade::api::device_api api, uint32_t& version) {
  if (api != reshade::api::device_api::vulkan) return false;
  // 2.0.0: a Vulkan game without DLSS presents through DirectX 12 (scene_feed/feed_vulkan.cpp); none of the others then.
  const uint32_t asked = version;
  if (mfgunlock::scenefeed::BeginVulkan(version)) return version != asked;
  // XMX's provider first (it sets the device's provider edit), then Streamline's hosted mode for games with
  // DLSS SR only; either may raise the instance to Vulkan 1.3.
  bool raised = mfgunlock::xemfg::native::vulkan::BeginXmxProvider(version);
  raised = mfgunlock::xemfg::native::vulkan::BeginStreamlineHost(version) || raised;
  return raised;
}
#endif

void OnPresentStartDiscovery(reshade::api::command_queue* /*queue*/,
                             reshade::api::swapchain* swapchain,
                             const reshade::api::rect* /*source_rect*/,
                             const reshade::api::rect* /*dest_rect*/,
                             uint32_t /*dirty_rect_count*/,
                             const reshade::api::rect* /*dirty_rects*/) {
  mfgunlock::slexit::g_presents.fetch_add(1, std::memory_order_relaxed);
  mfgunlock::startguard::OnPresent();
  if (mfgunlock::slhost::Hosting() && swapchain != nullptr)
    mfgunlock::slhost::OnPresent(reinterpret_cast<void*>(swapchain->get_native()));
  // 1.11.0 (X4): Dynamic MFG support, asked by the addon when the game never asks.
  mfgunlock::framecount::internal::ProbeDynamicSupport();
#if defined(MFGUNLOCK_NATIVE_XEMFG)
  if(swapchain==g_primary_swapchain.load(std::memory_order_acquire)) mfgunlock::dlssgdisplay::Observe(swapchain);
#endif
  if (swapchain != nullptr && !g_resident.load(std::memory_order_acquire)) {
    g_real_present_seen.store(true, std::memory_order_release);
#if defined(MFGUNLOCK_ENGINEERING_EXPERIMENTAL)
    // Once a real Present is observed, hot unload cannot establish CUDA quiescence.
    EnsureResident();
#endif
    if (mfgunlock::xmx::generator::Enabled() && EnsureResident()) mfgunlock::xmx::Release();
  }
  // A primary swapchain can disappear while an already-existing secondary
  // survives (resize, launcher/video swapchain, device recreation). Promote
  // the next presenting swapchain once instead of leaving HDR/API state stale.
  if (swapchain != nullptr &&
      g_primary_swapchain.load(std::memory_order_acquire) == nullptr) {
    reshade::api::swapchain* expected = nullptr;
    if (g_primary_swapchain.compare_exchange_strong(
            expected, swapchain, std::memory_order_acq_rel)) {
      if (auto* device = swapchain->get_device(); device != nullptr) {
        const auto back_buffer = swapchain->get_back_buffer(0);
        const auto desc = device->get_resource_desc(back_buffer);
        g_primary_swapchain_area.store(
            static_cast<uint64_t>(desc.texture.width) * desc.texture.height,
            std::memory_order_relaxed);
        ObservePrimaryApi(device);
      }
      mfgunlock::framecount::NotifySwapchainTransition();
    }
  }
  // 1.10.0 (plan 1.7): four times a second, not every Present. An HDR
  // transition reaches the quality guard within 250 ms.
  static ULONGLONG next_color_space_ms = 0;
  if (const ULONGLONG now = GetTickCount64(); swapchain != nullptr && now >= next_color_space_ms &&
      swapchain == g_primary_swapchain.load(std::memory_order_acquire)) {
    next_color_space_ms = now + 250;
    const auto color_space = swapchain->get_color_space();
    if (color_space != reshade::api::color_space::unknown) {
      if (mfgunlock::inputdiag::g_enabled.load(std::memory_order_relaxed)) {
        if (auto* device = swapchain->get_device(); device != nullptr) {
          const auto back_buffer = swapchain->get_back_buffer(0);
          const auto desc = device->get_resource_desc(back_buffer);
          mfgunlock::inputdiag::ObserveOutput(
              desc.texture.width, desc.texture.height,
              static_cast<uint32_t>(desc.texture.format),
              static_cast<uint32_t>(color_space));
        }
      }
      const bool hdr = IsHdrColorSpace(color_space);
      mfgunlock::framecount::NotifyHdrState(hdr);
    }
  }
  UpdateReflexPacingLab(swapchain);
#if defined(MFGUNLOCK_NATIVE_XEMFG) && defined(MFGUNLOCK_XEMFG_VULKAN)
  UpdateXmxVulkanPacing(swapchain);
#endif
  UpdateLatencyGuard(swapchain);
  mfgunlock::framecount::PublishLatencyGuardView();
  UpdateVramDiagnostics(swapchain);
  SampleFrameGenerationVram(swapchain);
#if defined(MFGUNLOCK_NATIVE_XEMFG) && defined(MFGUNLOCK_XEMFG_VULKAN)
  // 1.10.0 (item 3): NGX's Vulkan entry points, once _nvngx.dll is mapped (returns at once after that).
  if (mfgunlock::xemfg::native::vulkan::XmxProviderWanted() || mfgunlock::xemfg::native::vulkan::StreamlineHostWanted())
    mfgunlock::xemfg::native::vulkan::DiscoverNgx();
#endif
  WarnCreateMissingOnce();
  CheckDeviceRemoved(swapchain);
  StartDiscoveryWorker();
  RetryPresetHookFromPresent();
  LiveSwitchOnPresent();  // 1.12.2 (item 3)
  // 1.11.0 (H2): nvapi64.dll is usually mapped before the addon; returns at once once installed.
  if (mfgunlock::slhost::Wanted()) {
    static const auto ini = mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini";
    mfgunlock::nvapireflex::TryInstall(ini);
  }
  mfgunlock::vramtrace::Dump(mfgunlock::backend::Directory());
#if !defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
  if (g_render_api.load(std::memory_order_relaxed) ==
      DetectedRenderApi::kD3D12)
    mfgunlock::cudatemporal::TryInstall();
#endif
}

void OnFinishPresent(reshade::api::command_queue* /*queue*/,
                     reshade::api::swapchain* swapchain) {
  if (mfgunlock::slhost::Hosting() && swapchain != nullptr)
    mfgunlock::slhost::OnFinishPresent(reinterpret_cast<void*>(swapchain->get_native()));
  if (swapchain != nullptr &&
      swapchain == g_primary_swapchain.load(std::memory_order_acquire))
    mfgunlock::reflexpacing::RecordPresent();
}

void OnInitSwapchain(reshade::api::swapchain* swapchain, bool resize) {
  mfgunlock::sessionexit::OnInitSwapchain(resize);  // 1.11.0 (S1)
  mfgunlock::scguard::OnInitSwapchain(swapchain);  // 1.10.1 (plan item 7)
  // 1.12.1: Add frame generation's Streamline bypassed (sl_host.hpp, OnGameSwapchain).
  if (!resize && swapchain != nullptr && mfgunlock::slhost::Wanted() && swapchain->get_device() != nullptr &&
      swapchain->get_device()->get_api() == reshade::api::device_api::d3d12)
    mfgunlock::slhost::OnGameSwapchain(&mfgunlock::foreignhooks::SwapChainTakers);
  bool primary_transition = false;
  if (swapchain != nullptr) {
    if (auto* device = swapchain->get_device(); device != nullptr) {
      const auto back_buffer = swapchain->get_back_buffer(0);
      const auto desc = device->get_resource_desc(back_buffer);
      const uint64_t area = static_cast<uint64_t>(desc.texture.width) *
                            static_cast<uint64_t>(desc.texture.height);
      uint64_t selected_area = g_primary_swapchain_area.load(
          std::memory_order_relaxed);
      reshade::api::swapchain* selected = g_primary_swapchain.load(
          std::memory_order_acquire);
      if (selected == swapchain || selected == nullptr || area > selected_area) {
        g_primary_swapchain_area.store(area, std::memory_order_relaxed);
        g_primary_swapchain.store(swapchain, std::memory_order_release);
        ObservePrimaryApi(device);
        const auto color_space = swapchain->get_color_space();
        if (color_space != reshade::api::color_space::unknown) {
          const bool hdr = IsHdrColorSpace(color_space);
          mfgunlock::framecount::NotifyHdrState(hdr);
        }
        primary_transition = true;
      }
    }
  }
  if (primary_transition) {
    AcquireSRWLockExclusive(&g_reflex_waitable.lock);
    g_reflex_waitable.fallback_latched = false;
    if (mfgunlock::reflexpacing::WaitableRequested()) {
      mfgunlock::reflexpacing::g_fallback_reason.store(
          mfgunlock::reflexpacing::FallbackReason::kNone,
          std::memory_order_relaxed);
      mfgunlock::reflexpacing::g_waitable_state.store(
          mfgunlock::reflexpacing::WaitableState::kWaitingForSwapchain,
          std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_reflex_waitable.lock);
    mfgunlock::framecount::NotifySwapchainTransition();
#if !defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
    mfgunlock::cudatemporal::RequestHistoryReset();
#endif
  }
}

void OnDestroySwapchain(reshade::api::swapchain* swapchain, bool resize) {
  mfgunlock::sessionexit::OnDestroySwapchain(resize);  // 1.11.0 (S1)
#if defined(MFGUNLOCK_NATIVE_XEMFG)
  mfgunlock::dlssgdisplay::Retire(swapchain);
#endif
  AcquireSRWLockExclusive(&g_reflex_waitable.lock);
  if (swapchain != nullptr && swapchain == g_reflex_waitable.owner) {
    RestoreReflexWaitableLocked(
        swapchain, mfgunlock::reflexpacing::FallbackReason::kNotRequested);
    mfgunlock::reflexpacing::g_fallback_reason.store(
        mfgunlock::reflexpacing::FallbackReason::kSwapchainChanged,
        std::memory_order_relaxed);
    mfgunlock::reflexpacing::g_waitable_state.store(
        mfgunlock::reflexpacing::WaitableState::kWaitingForSwapchain,
        std::memory_order_release);
    g_reflex_waitable.fallback_latched = false;
  }
  ReleaseSRWLockExclusive(&g_reflex_waitable.lock);
  reshade::api::swapchain* expected = swapchain;
  if (g_primary_swapchain.compare_exchange_strong(
          expected, nullptr, std::memory_order_acq_rel)) {
    g_primary_swapchain_area.store(0, std::memory_order_relaxed);
    g_render_api.store(DetectedRenderApi::kUnknown, std::memory_order_relaxed);
    ClearDxgiDiagnostics();
    mfgunlock::framecount::NotifyDynamicD3D12(false, false, false);
    mfgunlock::framecount::NotifySwapchainTransition();
#if !defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
    mfgunlock::cudatemporal::RequestHistoryReset();
#endif
  }
}

// The synchronous maintenance on device and queue creation, timed (1.5.7).
// It stays synchronous: the worker starts only at the first Present, and this
// is one of the chances to commit the gates before NGX queries the provider.
// The first passes report how long the game's thread waited for it.
void RunCreationMaintenance(const char* event) {
  static std::atomic<unsigned int> reported{0};
  LARGE_INTEGER start{}, end{}, frequency{};
  QueryPerformanceCounter(&start);
  RunProviderMaintenance();
  TryPatchFrameCountCeiling();
  if (g_force_flip_meter_off.load(std::memory_order_relaxed)) TryPatchFlipMetering();
  mfgunlock::framecount::TryInstall();
  mfgunlock::loadhook::TryInstall();
  // 1.12.2: also for the frame generation preset, which the provider reads when it creates DLSS-G.
  if (mfgunlock::drsoverride::Wanted())
    mfgunlock::drsoverride::TryInstall(true);
  QueryPerformanceCounter(&end);
  QueryPerformanceFrequency(&frequency);
  if (reported.fetch_add(1, std::memory_order_relaxed) < 6 && frequency.QuadPart > 0) {
    std::stringstream s;
    s << "mfgunlock: provider maintenance on " << event << " took " << std::fixed << std::setprecision(2)
      << double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart) << " ms.";
    reshade::log::message(reshade::log::level::info, s.str().c_str());
  }
}

// These remain immediate, finite retries during graphics-device initialization. They do
// not start a thread and therefore cannot keep a temporary addon instance alive.
// 1.10.0 (plan 1.4): the PC, once, in the log, so a report starts with it.
// Not from DllMain: ReadMachine may load dxgi.dll, and that path runs
// under the loader lock when ReShade loads the addon early.
void LogSystemOnce() {
  static std::atomic_bool logged{false};
  if (logged.exchange(true, std::memory_order_relaxed)) return;
  const auto& machine = mfgunlock::system::ReadMachine();
  const auto hags = mfgunlock::system::ReadHags();
  reshade::log::message(hags == mfgunlock::system::Hags::kOff ? reshade::log::level::warning : reshade::log::level::info,
      ("mfgunlock: system: " + machine.gpu + "; driver " + machine.driver + "; Windows " + machine.windows +
       "; HAGS " + mfgunlock::system::HagsName(hags) +
       (hags == mfgunlock::system::Hags::kOff ? "; DLSS Frame Generation requires hardware-accelerated GPU scheduling." : "."))
          .c_str());
}

bool SceneFeedOnDevice(reshade::api::device* device);  // addon_scene_feed.inl

void OnInitDevice(reshade::api::device* device) {
  LogSystemOnce();
  // 1.10.0 diagnostic (vram_trace.hpp): MFG_VRAM_TRACE=1 only; the addon pins itself so the detours outlive no copy.
  if (mfgunlock::vramtrace::Wanted() && device != nullptr && device->get_api() == reshade::api::device_api::d3d12) {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&OnInitDevice), &self);
    mfgunlock::vramtrace::Install(reinterpret_cast<ID3D12Device*>(device->get_native()));
  }
  // 1.10.0 (sl_host.hpp): Streamline for games that call DLSS SR through NGX only.
  // 2.0.0: a game without DLSS goes to the scene feed instead (its own Streamline).
  if (SceneFeedOnDevice(device)) {
    if (PinResident("when a game without DLSS created its device")) TryInstallPresetHook();
  } else if (mfgunlock::slhost::Wanted() && device != nullptr && device->get_api() == reshade::api::device_api::d3d12) {
    mfgunlock::slhost::OnDevice(reinterpret_cast<ID3D12Device*>(device->get_native()));
    // The host pinned this copy; the NGX hooks must be in before the game creates DLSS SR.
    if (mfgunlock::slhost::Hosting() && PinResident("when the Streamline host started")) TryInstallPresetHook();
  }
  if (device != nullptr) {
    const DetectedRenderApi detected = RenderApiOf(device);
    const bool no_primary =
        g_primary_swapchain.load(std::memory_order_acquire) == nullptr;
    if (no_primary) {
      NotifyDynamicApi(detected);
    }

    const DetectedRenderApi previous = no_primary
        ? g_render_api.exchange(detected, std::memory_order_relaxed)
        : g_render_api.load(std::memory_order_relaxed);
    if (no_primary && previous != detected) {
      std::stringstream s;
      s << "mfgunlock: ReShade initialized a " << RenderApiName(detected) << " device";
      if (detected == DetectedRenderApi::kVulkan) {
        s << "; enabling the experimental Vulkan provider-discovery path.";
      } else {
        s << ".";
      }
      reshade::log::message(reshade::log::level::info, s.str().c_str());
    }
  }

  RunCreationMaintenance("device creation");
}

void OnInitCommandQueue(reshade::api::command_queue* /*queue*/) {
  RunCreationMaintenance("command queue creation");
#if !defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
  if (g_render_api.load(std::memory_order_relaxed) ==
      DetectedRenderApi::kD3D12)
    mfgunlock::cudatemporal::TryInstall();
#endif
}

// 1.10.0 (plan 5): the panel's text, by key (i18n/strings.hpp).
using mfgunlock::i18n::Str;
using mfgunlock::i18n::T;
#include "./addon_scene_feed.inl"  // 2.0.0; before the overlay and the panel, which show it
#include "./perf_overlay.inl"  // 1.11.0 (O); before the panel, which draws its settings
#include "./addon_dlss5.inl"   // 1.12.0 (DLSS 5); before the panel, which draws its page
#include "./addon_framewarp.inl"  // 1.13.0 (Frame Warp); before the panel, which draws its section
#include "./addon_layer_view.inl"  // 2.0.0; before the panel, which draws its section
namespace panelwin { inline void DrawSettings(); }  // 1.12.2: the General page draws its section
#include "./standalone_card.inl"  // 1.12.2 (item 4, stage 3): the Diagnostics page draws it
#include "./addon_overlay.inl"
#include "./panel_window.inl"  // 1.12.2 (item 4, stage 1): the floating window, after the panel it draws

void LoadConfig() {
  int value = 0;
  int legacy_fixed_output_cap = 0;
  bool legacy_fixed_output_cap_present = false;
  bool legacy_dynamic_source_cap = false;
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ExperimentalAdaptiveQuality", value))
    g_adaptive_quality.store(value != 0, std::memory_order_relaxed);
  g_configured_adaptive_quality.store(
      g_adaptive_quality.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "AdaptiveQualityProfile", value)) {
    g_adaptive_quality_profile.store(
        static_cast<unsigned int>(
            mfgunlock::adaptivequality::NormalizeProfile(
                static_cast<unsigned int>(value))),
        std::memory_order_relaxed);
  }
  g_configured_adaptive_quality_profile.store(
      g_adaptive_quality_profile.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "AdaptiveQualityV3Photometric", value))
    g_adaptive_quality_v3_photometric.store(value != 0,
                                             std::memory_order_relaxed);
  g_configured_adaptive_quality_v3_photometric.store(
      g_adaptive_quality_v3_photometric.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "AdaptiveQualityV3DirectionalBorder", value))
    g_adaptive_quality_v3_directional_border.store(
        value != 0, std::memory_order_relaxed);
  g_configured_adaptive_quality_v3_directional_border.store(
      g_adaptive_quality_v3_directional_border.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "AdaptiveQualityV3OrientedGeometry", value))
    g_adaptive_quality_v3_oriented_geometry.store(
        value != 0, std::memory_order_relaxed);
  g_configured_adaptive_quality_v3_oriented_geometry.store(
      g_adaptive_quality_v3_oriented_geometry.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "AdaptiveQualityV3StabilityMode", value)) {
    const auto normalized = mfgunlock::cudatemporal::NormalizeMode(
        static_cast<unsigned int>(value));
    g_adaptive_quality_v3_stability_mode.store(
        mfgunlock::qualitybuild::StabilityMode(static_cast<unsigned int>(normalized)),
        std::memory_order_relaxed);
  }
  g_configured_adaptive_quality_v3_stability_mode.store(
      g_adaptive_quality_v3_stability_mode.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "AdaptiveQualityV3InpaintMode", value)) {
    const auto normalized =
        mfgunlock::cudatemporal::NormalizeInpaintMode(
            static_cast<unsigned int>(value));
    g_adaptive_quality_v3_inpaint_mode.store(
        mfgunlock::qualitybuild::InpaintMode(static_cast<unsigned int>(normalized)),
        std::memory_order_relaxed);
  }
  g_configured_adaptive_quality_v3_inpaint_mode.store(
      g_adaptive_quality_v3_inpaint_mode.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
#if !defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
  mfgunlock::cudatemporal::Configure(
      mfgunlock::cudatemporal::NormalizeMode(
          g_adaptive_quality_v3_stability_mode.load(
              std::memory_order_relaxed)),
      mfgunlock::cudatemporal::NormalizeInpaintMode(
          g_adaptive_quality_v3_inpaint_mode.load(
              std::memory_order_relaxed)));
#endif
  if (reshade::get_config_value(nullptr, kConfigSection, "ExperimentalQualityRefinement", value))
    g_quality_refinement.store(value != 0, std::memory_order_relaxed);
  g_configured_quality_refinement.store(g_quality_refinement.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "ExperimentalBorderConfidence", value))
    g_border_confidence.store(value != 0, std::memory_order_relaxed);
  g_configured_border_confidence.store(g_border_confidence.load(std::memory_order_relaxed),
                                      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "ExperimentalGeometryConfidenceV2", value))
    g_geometry_confidence_v2.store(value != 0, std::memory_order_relaxed);
  g_configured_geometry_confidence_v2.store(
      g_geometry_confidence_v2.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  const bool adaptive_quality =
      g_adaptive_quality.load(std::memory_order_relaxed);
  // Adaptive Quality owns the complete confidence path. Legacy choices remain
  // loaded and saved for later A/B use, but cannot stack another refinement,
  // border taper or geometry variant on top of the unified suite.
  mfgunlock::thingeometry::g_refinement_enabled =
      !adaptive_quality &&
      g_quality_refinement.load(std::memory_order_relaxed);
  mfgunlock::thingeometry::g_adaptive_quality_enabled =
      adaptive_quality;
  mfgunlock::thingeometry::g_adaptive_quality_profile =
      mfgunlock::adaptivequality::NormalizeProfile(
          g_adaptive_quality_profile.load(std::memory_order_relaxed));
  mfgunlock::thingeometry::g_adaptive_quality_v3_photometric =
      g_adaptive_quality_v3_photometric.load(std::memory_order_relaxed);
  mfgunlock::thingeometry::g_adaptive_quality_v3_directional_border =
      g_adaptive_quality_v3_directional_border.load(
          std::memory_order_relaxed);
  mfgunlock::thingeometry::g_border_confidence_enabled =
      !adaptive_quality &&
      g_quality_refinement.load(std::memory_order_relaxed) &&
      g_border_confidence.load(std::memory_order_relaxed);
  mfgunlock::blackwell::g_refinement_enabled =
      !adaptive_quality &&
      g_quality_refinement.load(std::memory_order_relaxed);
  mfgunlock::blackwell::g_adaptive_quality_enabled =
      adaptive_quality;
  mfgunlock::blackwell::g_adaptive_quality_profile =
      mfgunlock::adaptivequality::NormalizeProfile(
          g_adaptive_quality_profile.load(std::memory_order_relaxed));
  mfgunlock::blackwell::g_adaptive_quality_v3_oriented_geometry =
      g_adaptive_quality_v3_oriented_geometry.load(std::memory_order_relaxed);
  mfgunlock::blackwell::g_adaptive_quality_v3_temporal_geometry =
      mfgunlock::cudatemporal::NormalizeMode(
          g_adaptive_quality_v3_stability_mode.load(
              std::memory_order_relaxed)) ==
      mfgunlock::cudatemporal::StabilityMode::kTemporal;
  mfgunlock::blackwell::g_adaptive_quality_v3_inpaint_mode =
      g_adaptive_quality_v3_inpaint_mode.load(std::memory_order_relaxed);
  mfgunlock::blackwell::g_geometry_confidence_v2_enabled =
      !adaptive_quality &&
      g_quality_refinement.load(std::memory_order_relaxed) &&
      g_geometry_confidence_v2.load(std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "Enabled", value)) {
    g_enabled.store(value != 0, std::memory_order_relaxed);
  }
  g_configured_enabled.store(g_enabled.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
  mfgunlock::framecount::g_addon_enabled.store(
      g_enabled.load(std::memory_order_relaxed), std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "MaxCount", value)) {
    if (value < static_cast<int>(kMinCount)) value = static_cast<int>(kMinCount);
    if (value > static_cast<int>(kMaxCount)) value = static_cast<int>(kMaxCount);
    g_max_count.store(static_cast<unsigned int>(value), std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection, "ForceFlipMeteringOff", value)) {
    g_force_flip_meter_off.store(value != 0, std::memory_order_relaxed);
  }
  g_configured_force_flip_meter_off.store(
      g_force_flip_meter_off.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "TemporalFix", value)) {
    g_temporal_fix.store(value != 0, std::memory_order_relaxed);
  }
  g_configured_temporal_fix.store(
      g_temporal_fix.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "BlackwellFrameworkKernels", value)) {
    g_blackwell_framework_kernels.store(value != 0, std::memory_order_relaxed);
  }
  g_configured_blackwell_framework_kernels.store(
      g_blackwell_framework_kernels.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ThinGeometryValidatedWarpBlend", value)) {
    g_thin_geometry_validated_warp_blend.store(value != 0,
                                                std::memory_order_relaxed);
  }
  g_configured_thin_geometry_validated_warp_blend.store(
      g_thin_geometry_validated_warp_blend.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "Rtx50QualityFixes",
                                value)) {
    g_rtx50_quality_fixes.store(value != 0, std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ThinGeometryPreviousScatter", value)) {
    g_thin_geometry_previous_scatter.store(value != 0,
                                            std::memory_order_relaxed);
  }
  g_configured_thin_geometry_previous_scatter.store(
      g_thin_geometry_previous_scatter.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ThinGeometryIntermediateScatter", value)) {
    g_thin_geometry_intermediate_scatter.store(value != 0,
                                                std::memory_order_relaxed);
  }
  g_configured_thin_geometry_intermediate_scatter.store(
      g_thin_geometry_intermediate_scatter.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "BoundaryArtifactMitigationMode", value)) {
    if (value < static_cast<int>(
                    mfgunlock::blackwell::SilhouetteGuardMode::Off) ||
        value > static_cast<int>(
                    mfgunlock::blackwell::SilhouetteGuardMode::Aggressive)) {
      value = static_cast<int>(
          mfgunlock::blackwell::SilhouetteGuardMode::Balanced);
    }
    g_silhouette_guard_mode.store(static_cast<unsigned int>(value),
                                  std::memory_order_relaxed);
  } else if (reshade::get_config_value(nullptr, kConfigSection,
                                       "SilhouetteBoundaryGuard", value)) {
    // Preserve the boolean used by the first experimental build. Its enabled
    // value maps to Balanced; the new key takes precedence after the user
    // explicitly chooses any mode, including Off.
    g_silhouette_guard_mode.store(
        static_cast<unsigned int>(
            value != 0
                ? mfgunlock::blackwell::SilhouetteGuardMode::Balanced
                : mfgunlock::blackwell::SilhouetteGuardMode::Off),
        std::memory_order_relaxed);
  }
  g_configured_silhouette_guard_mode.store(
      g_silhouette_guard_mode.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection, "RaiseFrameCeiling", value)) {
    g_raise_ceiling.store(value != 0, std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection, "RuntimeSelectionMode", value)) {
    if (value < static_cast<int>(
                    mfgunlock::framecount::RuntimeSelectionMode::kGameDefault) ||
        value > static_cast<int>(
                    mfgunlock::framecount::RuntimeSelectionMode::kForceOta)) {
      value = static_cast<int>(
          mfgunlock::framecount::RuntimeSelectionMode::kGameDefault);
    }
    mfgunlock::framecount::g_runtime_selection_mode.store(
        static_cast<unsigned int>(value), std::memory_order_relaxed);
  } else if (reshade::get_config_value(nullptr, kConfigSection,
                                       "ForceOTAPlugins", value) && value != 0) {
    // One-way compatibility with the older boolean setting. Once the new key
    // is saved it takes precedence, including when explicitly set to default.
    mfgunlock::framecount::g_runtime_selection_mode.store(
        static_cast<unsigned int>(
            mfgunlock::framecount::RuntimeSelectionMode::kForceOta),
        std::memory_order_relaxed);
  }
  // 1.12.2: the selection also answers SL_DLSS_OVERRIDE, the NVIDIA app's Streamline override, which is
  // what makes Streamline load NVIDIA's downloaded plugins when the game already sets the OTA flags.
  {
    const auto mode = static_cast<mfgunlock::framecount::RuntimeSelectionMode>(
        mfgunlock::framecount::g_runtime_selection_mode.load(std::memory_order_relaxed));
    mfgunlock::drsoverride::g_sl_override.store(
        mode == mfgunlock::framecount::RuntimeSelectionMode::kForceOta     ? 1u
        : mode == mfgunlock::framecount::RuntimeSelectionMode::kPreferLocal ? 2u
                                                                           : 0u,
        std::memory_order_relaxed);
  }
  g_configured_runtime_selection_mode.store(
      mfgunlock::framecount::g_runtime_selection_mode.load(
          std::memory_order_relaxed),
      std::memory_order_relaxed);
  // 1.8.3: safe mode starts once without the forced multiplier and the DLSS
  // presets; the saved values stay for the next start.
  const bool safe_mode = mfgunlock::support::g_safe_mode.load(std::memory_order_relaxed);
  if (!safe_mode && reshade::get_config_value(nullptr, kConfigSection, "ForceMultiplier", value)) {
    if (value != 0 && (value < 2 || value > 6)) value = 0;
    mfgunlock::framecount::g_force_multiplier.store(static_cast<unsigned int>(value),
                                                    std::memory_order_relaxed);
    mfgunlock::framecount::g_fixed_override_status.store(
        static_cast<unsigned int>(
            mfgunlock::forcepolicy::IsFixedMultiplier(
                static_cast<unsigned int>(value))
                ? mfgunlock::forcepolicy::FixedOverrideStatus::kPending
                : mfgunlock::forcepolicy::FixedOverrideStatus::kNative),
        std::memory_order_relaxed);
  }
  // 1.6 (plan B): 0 = the game's presets, else an sl::DLSSPreset value (J-M).
  if (!safe_mode && reshade::get_config_value(nullptr, kConfigSection, "DlssSuperResolutionPreset", value) &&
      value >= 0 && mfgunlock::dlsspreset::IsSelectable(static_cast<uint32_t>(value)))
    mfgunlock::dlsspreset::g_selected.store(static_cast<uint32_t>(value), std::memory_order_relaxed);
  // 1.6 (plan B.6): 0 = the game's presets, else an sl::DLSSDPreset value (D, E).
  if (!safe_mode && reshade::get_config_value(nullptr, kConfigSection, "DlssRayReconstructionPreset", value) &&
      value >= 0 && mfgunlock::dlsspreset::IsSelectableRr(static_cast<uint32_t>(value)))
    mfgunlock::dlsspreset::g_rr_selected.store(static_cast<uint32_t>(value), std::memory_order_relaxed);
  // 2.0.0: with a preset of ours the NVIDIA app's does not win (drs_override.hpp).
  mfgunlock::drsoverride::g_ngx_presets[0].chosen.store(mfgunlock::dlsspreset::g_selected.load(std::memory_order_relaxed) != 0,
                                                        std::memory_order_relaxed);
  mfgunlock::drsoverride::g_ngx_presets[1].chosen.store(mfgunlock::dlsspreset::g_rr_selected.load(std::memory_order_relaxed) != 0,
                                                        std::memory_order_relaxed);
  // 1.12.2: DLSS Frame Generation preset (0 = the game's or driver's, 1..3 = A..C), answered to the
  // provider's driver profile read (drs_override.hpp).
  if (!safe_mode && reshade::get_config_value(nullptr, kConfigSection, "DlssFrameGenerationPreset", value) &&
      value >= 0 && mfgunlock::drsoverride::IsSelectableFgPreset(static_cast<uint32_t>(value)))
    mfgunlock::drsoverride::g_fg_preset.store(static_cast<uint32_t>(value), std::memory_order_relaxed);
  mfgunlock::drsoverride::g_fg_preset_startup.store(
      mfgunlock::drsoverride::g_fg_preset.load(std::memory_order_relaxed), std::memory_order_relaxed);
  legacy_fixed_output_cap_present = reshade::get_config_value(
      nullptr, kConfigSection, "FixedOutputFpsCap",
      legacy_fixed_output_cap);
  // 1.8.3: Dynamic MFG is open with XMX for testing on RTX 40 (1.8 blocked it as
  // unvalidated). NVIDIA's runtime picks the count and XMX reads it per call, as
  // on RTX 50; g_game_dynamic_blocked stays available but is no longer set.
  if (reshade::get_config_value(nullptr, kConfigSection, "DynamicMFG", value))
    mfgunlock::framecount::g_dynamic_mfg_enabled.store(value != 0, std::memory_order_relaxed);
  // 1.8.5: Dynamic MFG ceiling (0 = Auto, 2..6), answered to Streamline's DRS read.
  if (!safe_mode && reshade::get_config_value(nullptr, kConfigSection, "DynamicMaxMultiplier", value) &&
      value >= 0 && mfgunlock::drsoverride::IsSelectable(static_cast<uint32_t>(value)))
    mfgunlock::drsoverride::g_max_multiplier.store(static_cast<uint32_t>(value), std::memory_order_relaxed);
#if defined(MFGUNLOCK_NATIVE_XEMFG)
  mfgunlock::drsoverride::g_ceiling_live.store(!safe_mode, std::memory_order_relaxed);  // 2.0.0
#endif
  if (reshade::get_config_value(nullptr, kConfigSection, "DynamicTargetFPS", value)) {
    if (value < 0 || value > 1000) value = 0;
    mfgunlock::framecount::g_dynamic_target_fps.store(
        static_cast<unsigned int>(value), std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection,
                               "DynamicReflexSourceCap", value)) {
    legacy_dynamic_source_cap = value != 0;
  }
  int configured_source_cap = 0;
  const bool source_cap_key_present = reshade::get_config_value(
      nullptr, kConfigSection, "ReflexSourceFpsCap", configured_source_cap);
  const auto source_cap = mfgunlock::pacing::ResolveSourceCapConfig(
      source_cap_key_present,
      configured_source_cap > 0
          ? static_cast<unsigned int>(configured_source_cap)
          : 0u,
      mfgunlock::framecount::g_dynamic_mfg_enabled.load(
          std::memory_order_relaxed),
      legacy_dynamic_source_cap,
      mfgunlock::framecount::g_dynamic_target_fps.load(
          std::memory_order_relaxed),
      legacy_fixed_output_cap_present,
      legacy_fixed_output_cap > 0
          ? static_cast<unsigned int>(legacy_fixed_output_cap)
          : 0u,
      mfgunlock::framecount::g_force_multiplier.load(
          std::memory_order_relaxed));
  mfgunlock::framecount::g_reflex_source_fps_cap.store(
      source_cap.output_fps, std::memory_order_relaxed);
  g_source_cap_config_origin.store(
      static_cast<unsigned int>(source_cap.origin),
      std::memory_order_relaxed);
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ReflexModeOverride", value)) {
    mfgunlock::reflexpacing::g_mode_override.store(
        static_cast<uint32_t>(
            mfgunlock::pacing::NormalizeReflexModeOverride(
                static_cast<uint32_t>(value))),
        std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ReflexPacingMethod", value)) {
    mfgunlock::reflexpacing::g_pacing_method.store(
        static_cast<uint32_t>(
            mfgunlock::pacing::NormalizeReflexPacingMethod(
                static_cast<uint32_t>(value))),
        std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ReflexVrrHeadroomEnabled", value)) {
    mfgunlock::reflexpacing::g_headroom_enabled.store(
        value != 0, std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "ReflexVrrHeadroomBasisPoints", value)) {
    mfgunlock::reflexpacing::g_headroom_basis_points.store(
        mfgunlock::pacing::NormalizeHeadroomBasisPoints(
            static_cast<uint32_t>(value)),
        std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection,
                                "LatencyGuardMode", value)) {
    if (value < static_cast<int>(
                    mfgunlock::pacing::LatencyGuardMode::kOff) ||
        value > static_cast<int>(
                    mfgunlock::pacing::LatencyGuardMode::kAutomatic)) {
      value = static_cast<int>(
          mfgunlock::pacing::LatencyGuardMode::kMonitor);
    }
    mfgunlock::framecount::g_latency_guard_mode.store(
        static_cast<unsigned int>(value), std::memory_order_relaxed);
  }
  if (reshade::get_config_value(nullptr, kConfigSection, "HDRCompatibilityMode", value)) {
    if (value < static_cast<int>(mfgunlock::framecount::HdrCompatibilityMode::kNative) ||
        value > static_cast<int>(
                    mfgunlock::framecount::HdrCompatibilityMode::kFinalColorFallback)) {
      value = static_cast<int>(
          mfgunlock::framecount::HdrCompatibilityMode::kAutomaticHybrid);
    }
    mfgunlock::framecount::g_hdr_compatibility_mode.store(
        static_cast<unsigned int>(value), std::memory_order_relaxed);
  } else if (reshade::get_config_value(nullptr, kConfigSection,
                                       "HDRUIRecomposition", value)) {
    // Preserve an explicit legacy opt-in. A legacy false value represented the
    // absence of that experiment, not a deliberate request to bypass every
    // quality guard, so migrate it to the new recommended automatic mode.
    mfgunlock::framecount::g_hdr_compatibility_mode.store(
        static_cast<unsigned int>(
            value != 0 ? mfgunlock::framecount::HdrCompatibilityMode::kUiRecomposition
                       : mfgunlock::framecount::HdrCompatibilityMode::kAutomaticHybrid),
        std::memory_order_relaxed);
  }
  // When neither the current nor legacy key exists, this is a fresh
  // configuration and the atomic's Native default remains active.
  if (reshade::get_config_value(nullptr, kConfigSection, "DepthEdgeGuardLevel", value)) {
    if (value < 0 || value > 4) value = 0;
    mfgunlock::framecount::g_depth_edge_guard_level.store(
        static_cast<unsigned int>(value), std::memory_order_relaxed);
  } else if (reshade::get_config_value(nullptr, kConfigSection,
                                       "DisocclusionGuardLevel", value)) {
    // Preserve the selection made by the earlier experimental build while the
    // renamed key makes its purpose clearer going forward.
    if (value < 0 || value > 4) value = 0;
    mfgunlock::framecount::g_depth_edge_guard_level.store(
        static_cast<unsigned int>(value), std::memory_order_relaxed);
  }
  const auto stability_mode = mfgunlock::cudatemporal::NormalizeMode(
      g_adaptive_quality_v3_stability_mode.load(std::memory_order_relaxed));
  std::ostringstream stability_log;
  stability_log << "mfgunlock: Adaptive Quality V3.2 stability requested=";
  if (stability_mode ==
      mfgunlock::cudatemporal::StabilityMode::kTemporal) {
    stability_log
        << "Temporal Stable; effective=Local Stable until exact-provider CUDA probe validation.";
  } else {
    stability_log << "Local Stable; effective=Local Stable; CUDA history disabled.";
  }
  reshade::log::message(reshade::log::level::info,
                        stability_log.str().c_str());
  const auto inpaint_mode =
      mfgunlock::cudatemporal::NormalizeInpaintMode(
          g_adaptive_quality_v3_inpaint_mode.load(
              std::memory_order_relaxed));
  std::ostringstream inpaint_log;
  inpaint_log << "mfgunlock: Adaptive Quality V3.4 inpaint requested="
              << (inpaint_mode ==
                          mfgunlock::cudatemporal::InpaintMode::kTemporal
                      ? "Temporal V3; effective=Local V3 until exact kernel/ABI/phase validation."
                      : inpaint_mode ==
                                mfgunlock::cudatemporal::InpaintMode::kLocal
                            ? "Local V3; confidence history disabled."
                            : "V2 Compatibility; explicit compatibility mode or invalid-value fallback.");
  reshade::log::message(reshade::log::level::info,
                        inpaint_log.str().c_str());
#if defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
  reshade::log::message(reshade::log::level::info,
      "mfgunlock: Local low-overhead build; V2 inpaint; confidence history, CUDA/NVAPI launch hooks and backend barriers disabled. Saved temporal keys preserved but ignored; native pacing remains the default. Output caps require a native sleep path; Game controlled accepts fresh driver-confirmed MFG.");
#if defined(MFGUNLOCK_RELEASE_1_4_5)
  reshade::log::message(reshade::log::level::info,
      "mfgunlock: Release 1.4.5 Engineering; exact content profiles; offline validated only; restart required after first Present.");
#elif defined(MFGUNLOCK_ENGINEERING_EXPERIMENTAL)
  reshade::log::message(reshade::log::level::info,
      "mfgunlock: Experimental 1.4.4 Engineering; exact content profiles; offline validated only; restart required after first Present.");
#elif defined(MFGUNLOCK_RELEASE_1_4_4)
  reshade::log::message(reshade::log::level::info,
      "mfgunlock: Release 1.4.4; DLSS-G 310.9.16 + Streamline 2.14.16 hotfix; exact provider and kernel validation; Local Stable geometry; V2 inpaint.");
#elif defined(MFGUNLOCK_RELEASE_1_4_3)
  reshade::log::message(reshade::log::level::info,
      "mfgunlock: Release 1.4.3; continuous border axes (48 registers, zero local/spill); paired diagonal consensus; V2 inpaint; no new resource reads.");
#elif defined(MFGUNLOCK_CONTINUOUS_BORDER_AXES)
  reshade::log::message(reshade::log::level::info,
      "mfgunlock: 1.4.2-base Border Axis Candidate; both border axes interpolated continuously; no new resource reads; in-game validation pending.");
#elif defined(MFGUNLOCK_LOCAL_STABILITY)
  reshade::log::message(reshade::log::level::info,
      "mfgunlock: Release 1.4.2; continuous subpixel border (48 registers, zero local/spill); paired diagonal consensus (40 registers, 39680 B text, 7776 B shared, zero local/spill); InputMvecProcessing unchanged.");
#endif
#endif
}

}  // namespace

extern "C" __declspec(dllexport) constexpr const char* NAME = "MFG Unlock";
extern "C" __declspec(dllexport) constexpr const char* DESCRIPTION =
#if defined(MFGUNLOCK_NATIVE_XEMFG)
    "MFG Unlock 2.1.1 - DLSS-G and XeMFG backends";
#elif defined(MFGUNLOCK_DUAL_BACKEND)
    "Dual Backend Preview X1 - official 1.4.5 base; DLSS-G and XeMFG via OptiScaler; gameplay validation pending";
#elif defined(MFGUNLOCK_RELEASE_1_4_5)
    "Release 1.4.5 - Engineering & Reliability; Local Stable; V2 Compatibility; in-game validation pending";
#elif defined(MFGUNLOCK_ENGINEERING_EXPERIMENTAL)
    "Experimental 1.4.4 Engineering - content profiles, transactional patches, resource lifetime and acknowledged pacing trials; in-game validation pending";
#elif defined(MFGUNLOCK_RELEASE_1_4_4)
    "Release 1.4.4 - DLSS-G 310.9.16 Hotfix; Streamline 2.14.16; Local low-overhead; V2 inpaint; no confidence history or CUDA/NVAPI launch interception";
#elif defined(MFGUNLOCK_RELEASE_1_4_3)
    "Release 1.4.3 - Continuous Border Stability; Local low-overhead; V2 inpaint; no confidence history or CUDA/NVAPI launch interception";
#elif defined(MFGUNLOCK_CONTINUOUS_BORDER_AXES)
    "1.4.2-base - Border Axis Candidate; Local low-overhead; V2 inpaint; no confidence history or CUDA/NVAPI launch interception";
#elif defined(MFGUNLOCK_LOCAL_STABILITY)
    "Release 1.4.2 - Local Stability & CPU Overhead; Local low-overhead; V2 inpaint; no confidence history or CUDA/NVAPI launch interception";
#elif defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
    "Local low-overhead; V2 inpaint; no confidence history or CUDA/NVAPI launch interception";
#else
    "Reports DLSSG.MultiFrameCountMax so Streamline offers multi-frame generation";
#endif

BOOL APIENTRY DllMain(HMODULE h_module, DWORD fdw_reason, LPVOID lpv_reserved) {
  switch (fdw_reason) {
    case DLL_PROCESS_ATTACH: {
      g_self_module = h_module;
      if (!reshade::register_addon(h_module)) return FALSE;
      mfgunlock::support::BeginSession(mfgunlock::backend::Directory());
      mfgunlock::sessionexit::SetFolder(mfgunlock::backend::Directory());  // 1.11.0 (S1)
      // 1.11.0 (R1): MFGAdaUnlock-hang.txt always; its minidump with [Diagnostics] CrashDump=1.
      mfgunlock::hangwatch::Configure(
          mfgunlock::backend::Directory(),
          mfgunlock::crash::Enabled(mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini"));
      // 1.10.0 (plan XMX/Vulkan/VRAM, item 4): before the game can call slInit (force_fg.hpp).
      // [DLSSG] AddFrameGeneration (the panel's single switch) turns on both routes;
      // each stays inert where it does not apply (sl_host.hpp).
      {
        const auto ini = (mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini");
        // The two earlier switches become the panel's single one, so the panel
        // shows what runs and its Off turns both off.
        if (GetPrivateProfileIntW(L"DLSSG", L"AddFrameGeneration", -1, ini.c_str()) == -1 &&
            (GetPrivateProfileIntW(L"DLSSG", L"ForceFrameGeneration", 0, ini.c_str()) != 0 ||
             GetPrivateProfileIntW(L"DLSSG", L"HostStreamline", 0, ini.c_str()) != 0)) {
          WritePrivateProfileStringW(L"DLSSG", L"AddFrameGeneration", L"1", ini.c_str());
          WritePrivateProfileStringW(L"DLSSG", L"ForceFrameGeneration", nullptr, ini.c_str());
          WritePrivateProfileStringW(L"DLSSG", L"HostStreamline", nullptr, ini.c_str());
        }
        // 1.12.0 (DLSS 5): the hook before the game's frame generation goes in only when wanted at load.
        mfgunlock::framecount::internal::g_nr_wanted.store(
            GetPrivateProfileIntW(L"DLSS5", L"Enabled", 0, ini.c_str()) != 0, std::memory_order_relaxed);
        mfgunlock::framecount::g_force_fg_enabled.store(
            GetPrivateProfileIntW(L"DLSSG", L"ForceFrameGeneration", 0, ini.c_str()) != 0 ||
                GetPrivateProfileIntW(L"DLSSG", L"AddFrameGeneration", 0, ini.c_str()) != 0,
            std::memory_order_relaxed);
        // 1.11.0 (F2): MFG Unlock's sl.dlss_g.dll may be lent to a game that ships none.
        mfgunlock::framecount::internal::g_force_fg_our_streamline =
            mfgunlock::sllocation::Ours().folder.wstring();  // 1.12.2 (item 5): wherever it was found
      }
      // 1.10.0 (dashdogy B1): opt-in crash record and dump (crash_record.hpp).
#if defined(MFGUNLOCK_BUILD_LABEL)
      // 2.0.0: a tester build records crashes unless [Diagnostics] CrashDump=0: the Frame Warp crash on an
      // RTX 3050 (Miles Morales) ended the log in silence, with nothing to say where.
      if (GetPrivateProfileIntW(L"Diagnostics", L"CrashDump", 1,
                                (mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini").c_str()) != 0)
#else
      if (mfgunlock::crash::Enabled(mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini"))
#endif
        mfgunlock::crash::Install(mfgunlock::backend::Directory());
      // 1.10.0: Streamline's own log, before the game can call slInit. Every
      // ReShade startup copy runs this; the second finds the variables set.
      if (mfgunlock::streamlinelog::Requested()) {
        const auto state = mfgunlock::streamlinelog::Apply(mfgunlock::backend::Directory(), mfgunlock::streamlinelog::Configured());
        if (state == mfgunlock::streamlinelog::State::kSet || state == mfgunlock::streamlinelog::State::kFailed)
          reshade::log::message(state == mfgunlock::streamlinelog::State::kFailed ? reshade::log::level::warning
                                                                                   : reshade::log::level::info,
                                ("mfgunlock: Streamline log requested: " + mfgunlock::streamlinelog::Describe(state) + ".").c_str());
      }
      if (mfgunlock::support::ConsumeSafeMode(mfgunlock::backend::Directory()))
        reshade::log::message(reshade::log::level::warning,
            "mfgunlock: safe mode for this start: no DLSS preset, XMX or forced multiplier; the settings are kept.");
      {
        // Read by ReShade when it builds its fonts, after add-ons have loaded.
        int font_offered = 0;
        reshade::get_config_value(nullptr, kConfigSection, "PanelFontOffered", font_offered);
        char current_font[8] = "";
        size_t current_font_size = sizeof(current_font);
        const bool has_font = reshade::get_config_value(nullptr, "STYLE", "Font", current_font, &current_font_size) && current_font[0] != 0;
        std::error_code font_error;
        if (mfgunlock::support::ShouldApplyPanelFont(font_offered != 0, has_font, std::filesystem::exists(mfgunlock::support::kPanelFontPath, font_error)))
          reshade::set_config_value(nullptr, "STYLE", "Font", mfgunlock::support::kPanelFontValue);
        if (font_offered == 0) reshade::set_config_value(nullptr, kConfigSection, "PanelFontOffered", 1);
        // 1.10.0 (plan 5): the panel's language, and a font that can draw it.
        mfgunlock::ui::InitLanguage();
      }
      const auto saved_backend = mfgunlock::backend::Read();
      mfgunlock::backend::active = mfgunlock::backend::Effective(saved_backend);
      scenefeeddrive::Startup();  // 2.0.0
#if defined(MFGUNLOCK_NATIVE_XEMFG) && defined(MFGUNLOCK_XEMFG_VULKAN)
      {
        // 1.10.0: ReShade as the Vulkan layer (ReShade64.dll), not as a D3D/OpenGL proxy DLL.
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(reshade::internal::get_reshade_module_handle(), path, MAX_PATH);
        std::wstring stem = std::filesystem::path(path).stem().wstring();
        for (auto& c : stem) c = static_cast<wchar_t>(towlower(c));
        const bool proxy = stem == L"dxgi" || stem == L"d3d9" || stem == L"d3d10" || stem == L"d3d11" || stem == L"d3d12" ||
                           stem == L"opengl32" || stem == L"dinput8" || stem == L"ddraw";
        mfgunlock::xemfg::native::vulkan::SetVulkanLayerHost(!proxy && GetModuleHandleW(L"vulkan-1.dll") != nullptr);
      }
      // 1.10.0: XMX on Vulkan stays resident like XeMFG. ReShade loads the addon
      // for the game's first Vulkan instance and unloads both with it; DOOM: The
      // Dark Ages then ran the freed copy's Vulkan hooks, or a reloaded ReShade
      // never saw this pinned module register. ReShade and this module stay;
      // Intel's runtime pair is started for the provider (AttachModel; without
      // it the pair's preparation failed with "module_pin").
      if (mfgunlock::backend::active == mfgunlock::backend::Kind::DlssG &&
          mfgunlock::xemfg::native::vulkan::XmxProviderWanted()) {
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(reshade::internal::get_reshade_module_handle()), &pinned);
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(h_module), &pinned);
        mfgunlock::xemfg::AttachModel(h_module);
      } else
#endif
      // 1.10.0: the same for every Vulkan game on the DLSS-G backend. The first
      // instance's copy patches DLSS-G and stays mapped (its hooks), so the
      // reloaded ReShade got "No add-on was registered" and DOOM: The Dark Ages
      // ran without the panel, XMX or Reflex controls. ReShade stays loaded too.
      if (mfgunlock::backend::active == mfgunlock::backend::Kind::DlssG &&
          GetModuleHandleW(L"vulkan-1.dll") != nullptr) {
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(reshade::internal::get_reshade_module_handle()), &pinned);
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(h_module), &pinned);
      }
      if (mfgunlock::backend::active != mfgunlock::backend::Kind::DlssG) {
#if defined(MFGUNLOCK_NATIVE_XEMFG)
        if(mfgunlock::backend::active==mfgunlock::backend::Kind::XeMfg) {
          // XeMFG pins this module, so DllMain never runs again in this process.
          // A game that unloads ReShade (RDR2 with another addon present) would
          // leave a later ReShade instance without this addon; ReShade stays too.
          HMODULE reshade_module = nullptr;
          if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                  reinterpret_cast<LPCWSTR>(reshade::internal::get_reshade_module_handle()), &reshade_module)) {
            reshade::log::message(reshade::log::level::warning,
                "mfgunlock: could not keep ReShade resident; the addon may not survive a ReShade reload.");
          }
          mfgunlock::xemfg::native::Attach(h_module);
          // 1.11.0 (S1): this module is pinned, so the session's exit signals can go in here too.
          reshade::register_event<reshade::addon_event::init_swapchain>(
              [](reshade::api::swapchain*, bool resize) {
                mfgunlock::sessionexit::InstallTerminateHook();
                mfgunlock::sessionexit::OnInitSwapchain(resize);
              });
          reshade::register_event<reshade::addon_event::destroy_swapchain>(
              [](reshade::api::swapchain*, bool resize) { mfgunlock::sessionexit::OnDestroySwapchain(resize); });
          perfosd::Register();  // 1.11.0 (O)
          panelwin::Register();  // 1.12.2 (item 4, stage 1)
          dlss5::RegisterXemfg();  // 1.12.1 (D3)
        }
#endif
        reshade::register_overlay("MFG Unlock", OnRegisterOverlay);
        reshade::log::message(reshade::log::level::info,
            "mfgunlock: XeMFG/disabled startup; DLSS-G writers, discovery and Reflex controls bypassed.");
        break;
      }
      // 1.5.2: the load context for reports (the DLSS-G route maps only the
      // 1.4.5 static imports; XeMFG's DLLs are delay-loaded).
      reshade::log::message(reshade::log::level::info,
          saved_backend == mfgunlock::backend::Kind::Invalid
              ? (HasEarlyLoadEntry() ? "mfgunlock: DLSS-G backend (saved backend preference invalid; DLSS-G used); loaded from ReShade DllMain"
                                     : "mfgunlock: DLSS-G backend (saved backend preference invalid; DLSS-G used); normal addon loading")
              : (HasEarlyLoadEntry() ? "mfgunlock: DLSS-G backend; loaded from ReShade DllMain"
                                     : "mfgunlock: DLSS-G backend; normal addon loading"));
#if defined(MFGUNLOCK_BUILD_LABEL)
      reshade::log::message(reshade::log::level::info, "mfgunlock: build " MFGUNLOCK_BUILD_LABEL " (test build, not a release)");
#endif
      LoadConfig();
      standalonecard::Startup();  // 1.12.2 (item 4, stage 3)
      g_is_star_wars_outlaws = CurrentProcessNameIs(L"Outlaws.exe");
      g_is_monster_hunter_wilds =
          CurrentProcessNameIs(L"MonsterHunterWilds.exe");
      if (g_is_star_wars_outlaws) {
        mfgunlock::framecount::g_outlaws_get_state_compat.store(
            true, std::memory_order_relaxed);
        mfgunlock::framecount::g_dynamic_game_compat_blocked.store(
            true, std::memory_order_relaxed);
        reshade::log::message(
            reshade::log::level::info,
            "mfgunlock: Star Wars Outlaws compatibility path active: native startup state and telemetry retained; Dynamic MFG is blocked while fixed/game-controlled MFG remains available.");
      }
      if (g_is_monster_hunter_wilds) {
        int acknowledged_revision = 0;
        const bool acknowledged = reshade::get_config_value(
            nullptr, kConfigSection,
            "MonsterHunterRestartNoticeRevision", acknowledged_revision);
        const bool pending =
            !acknowledged ||
            acknowledged_revision < kMonsterHunterRestartNoticeRevision;
        g_monster_hunter_restart_notice_pending.store(
            pending, std::memory_order_release);
        if (pending) {
          reshade::log::message(
              reshade::log::level::warning,
              "mfgunlock: Monster Hunter Wilds first-launch notice pending: let shader.cache2 compilation finish, then fully restart the game before evaluating frame pacing.");
        }
      }
      if (mfgunlock::framecount::g_runtime_selection_mode.load(
              std::memory_order_relaxed) !=
              static_cast<unsigned int>(
                  mfgunlock::framecount::RuntimeSelectionMode::kGameDefault) &&
          !HasEarlyLoadEntry()) {
        reshade::log::message(
            reshade::log::level::warning,
            "mfgunlock: a non-default Streamline runtime policy is selected, but the addon is not in ADDON.LoadFromDllMain. Games that call slInit before normal addon loading require early loading; use the overlay button and restart.");
      }

      // Current providers keep their native pacing unless the user explicitly
      // requests the legacy software-flip compatibility path. Only that opt-in
      // path requires a verified field patch before a raised count is sent.
      mfgunlock::framecount::g_ensure_pacing = []() { TryPatchFlipMetering(); };
      mfgunlock::framecount::g_pacing_ready = []() {
        return mfgunlock::pacing::IsReady(
            g_force_flip_meter_off.load(std::memory_order_relaxed),
            g_flip_meter_patched.load(std::memory_order_acquire));
      };

      // Install load-time discovery before the bootstrap scan. Already mapped
      // providers are found by that one shared scan; anything mapped later is
      // patched directly here without enumerating modules from Present.
      mfgunlock::loadhook::g_on_interposer_loaded = []() {
        mfgunlock::framecount::TryInstall();
        mfgunlock::xmx::preada::TryInstallStreamline();
      };
      mfgunlock::loadhook::g_on_dlssg_loaded = ProcessLoadedDlssgModule;
      // 1.10.1 (plan item 1): Add frame generation's own interposer beside another addon's.
      mfgunlock::slmodule::g_rehook.store(
          []() {
            mfgunlock::framecount::Uninstall();
            mfgunlock::framecount::TryInstall();
            mfgunlock::xmx::preada::RehookStreamline();
            reshade::log::message(reshade::log::level::info,
                                  "mfgunlock: another sl.interposer.dll is loaded without Streamline started; "
                                  "the Streamline hooks moved to MFG Unlock's own copy (Add frame generation).");
          },
          std::memory_order_release);
      mfgunlock::framecount::internal::g_before_frame_generation.store(BeforeFrameGeneration, std::memory_order_release);
      // 1.12.2 (item 3): the live switch's steps, from the game's slSetConstants (addon_live_switch.inl).
      if (mfgunlock::liveswitch::SettingOn())
        mfgunlock::framecount::internal::g_live_switch_step.store(&LiveSwitchStep, std::memory_order_release);
#if defined(MFGUNLOCK_NATIVE_XEMFG)
      // 2.0.0: the same steps, plus the Dynamic MFG ceiling and the frame generation preset.
      if (!mfgunlock::support::g_safe_mode.load(std::memory_order_relaxed))
        mfgunlock::framecount::internal::g_live_switch_step.store(&LiveSettingsStep, std::memory_order_release);
#endif
      // 1.10.0 (dashdogy A3): Off once NVIDIA's runtime keeps refusing on RTX 20/30.
      mfgunlock::framecount::internal::g_hold_off.store(&mfgunlock::xmx::preada::HoldOff, std::memory_order_release);
      // 1.8.5: RTX 20/30 with XMX. Streamline keeps or drops sl.dlss_g inside
      // slInit, so the admission must cover that call.
      // The Dynamic MFG ceiling also needs slInit: Streamline may read the
      // driver profile while it loads its plugins.
      mfgunlock::framecount::internal::g_init_scope.store(
          [](bool begin) {
            if (begin && mfgunlock::drsoverride::Wanted())
              mfgunlock::drsoverride::TryInstall(true);
            mfgunlock::xmx::preada::InitScope(begin);
          },
          std::memory_order_release);
      mfgunlock::framecount::internal::g_init_wanted.store(
          []() {
            return mfgunlock::xmx::preada::InitHookWanted() ||
                   mfgunlock::drsoverride::g_max_multiplier.load(std::memory_order_relaxed) != 0 ||
                   // 1.10.0 (force_fg.hpp): DLSS-G is added inside slInit.
                   mfgunlock::framecount::g_force_fg_enabled.load(std::memory_order_relaxed);
          },
          std::memory_order_release);
      if (mfgunlock::drsoverride::Wanted())
        mfgunlock::drsoverride::TryInstall();
      TryAutoEarlyLoad();
      mfgunlock::loadhook::g_on_dlssg_plugin_loaded = ProcessLoadedStreamlineDlssgPlugin;
      // 1.11.0 (H2): also the guard for the game's own NVAPI Reflex while the host runs.
      mfgunlock::loadhook::g_on_nvapi_loaded = []() {
        mfgunlock::xmx::preada::OnNvapiLoaded();
        mfgunlock::nvapireflex::TryInstall(mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini");
      };
      mfgunlock::loadhook::g_on_ngx_loaded = []() {
        TryInstallPresetHook();
        mfgunlock::xmx::preada::TryInstallRequirements();
      };
      mfgunlock::loadhook::TryInstall();
      RunProviderMaintenance();
      TryPatchFrameCountCeiling();
      if (g_force_flip_meter_off.load(std::memory_order_relaxed)) TryPatchFlipMetering();
      mfgunlock::framecount::TryInstall();

      reshade::register_overlay("MFG Unlock", OnRegisterOverlay);
      reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
      // 1.10.0 (hud_capture.hpp): the HUD fix of the Streamline host.
      if (mfgunlock::slhost::Wanted()) mfgunlock::hudcapture::Register(mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini");
      // 1.10.1 (plan item 7): the game's swap chain request, before other addons change it.
      // 1.12.2 (item 5): always, read-only: the panel reports a game's FP16 HDR swap chain under DLSS-G too.
      mfgunlock::scguard::Register();
#if defined(MFGUNLOCK_NATIVE_XEMFG) && defined(MFGUNLOCK_XEMFG_VULKAN)
      if (scenefeeddrive::OptionOn() || mfgunlock::xemfg::native::vulkan::XmxProviderWanted() || mfgunlock::xemfg::native::vulkan::StreamlineHostWanted())
        reshade::register_event<reshade::addon_event::create_device>(OnCreateDeviceXmxVulkan);
#endif
      reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
      reshade::register_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
      reshade::register_event<reshade::addon_event::init_command_queue>(OnInitCommandQueue);
      reshade::register_event<reshade::addon_event::present>(OnPresentStartDiscovery);
      perfosd::Register();  // 1.11.0 (O)
      panelwin::Register();  // 1.12.2 (item 4, stage 1)
      dlss5::Register();    // 1.12.0 (DLSS 5)
      framewarp::Register();  // 1.13.0 (Frame Warp); after DLSS 5, so it warps NR's frame
      layerviewdrive::Register();  // 2.0.0; after both, so it is the last over the game's frame
      reshade::register_event<reshade::addon_event::finish_present>(OnFinishPresent);
      break;
    }
    case DLL_PROCESS_DETACH:
      // Only the game's exit ends the session: ReShade unloading a startup
      // copy is not one, and the marker's count must survive it.
      if (lpv_reserved != nullptr) {
        mfgunlock::support::EndSession(mfgunlock::backend::Directory());
        mfgunlock::startguard::Disarm();
      }
      // 1.10.0 (dashdogy B1): an unloading copy takes its crash filter with it.
      else mfgunlock::crash::Uninstall();
#if defined(MFGUNLOCK_NATIVE_XEMFG) && defined(MFGUNLOCK_XEMFG_VULKAN)
      // 1.10.0: and its Vulkan hooks (XMX on Vulkan installs them in the first
      // instance's copy; native_vulkan.cpp).
      if (lpv_reserved == nullptr) mfgunlock::xemfg::native::vulkan::UninstallForUnload();
#endif
      // During process termination Windows is already reclaiming every mapped
      // image. Avoid detour transactions and stale provider-memory restores
      // under the loader lock; explicit addon unload still performs cleanup.
      if (lpv_reserved != nullptr) break;
      if (mfgunlock::backend::active != mfgunlock::backend::Kind::DlssG) {
        reshade::unregister_overlay("MFG Unlock", OnRegisterOverlay);
        reshade::unregister_addon(h_module);
        break;
      }
      reshade::unregister_event<reshade::addon_event::finish_present>(OnFinishPresent);
      reshade::unregister_event<reshade::addon_event::present>(OnPresentStartDiscovery);
      perfosd::Unregister();
      panelwin::Unregister();
      dlss5::Unregister();
      layerviewdrive::Unregister();  // 2.0.0
      framewarp::Unregister();
      reshade::unregister_event<reshade::addon_event::init_command_queue>(OnInitCommandQueue);
      reshade::unregister_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
      reshade::unregister_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
      mfgunlock::scguard::Unregister();
      reshade::unregister_event<reshade::addon_event::init_device>(OnInitDevice);
      reshade::unregister_overlay("MFG Unlock", OnRegisterOverlay);
      AcquireSRWLockExclusive(&g_reflex_waitable.lock);
      if (g_reflex_waitable.owner != nullptr) {
        RestoreReflexWaitableLocked(
            g_reflex_waitable.owner,
            mfgunlock::reflexpacing::FallbackReason::kNotRequested);
      }
      ReleaseSRWLockExclusive(&g_reflex_waitable.lock);
#if !defined(MFGUNLOCK_LOCAL_LOW_OVERHEAD)
      mfgunlock::cudatemporal::Uninstall();
#endif
      mfgunlock::loadhook::Uninstall();
      mfgunlock::framecount::Uninstall();
      mfgunlock::xmx::Uninstall();
      UninstallPresetHook();
      mfgunlock::xmx::preada::Uninstall();
      mfgunlock::drsoverride::Uninstall();
      RestoreThinGeometry();
      RestoreMidpoint();
      RestoreDlssgArchGate();
      RestoreFrameCountCeiling();
      RestoreFlipMetering();
      reshade::unregister_addon(h_module);
      break;
    default:
      break;
  }
  return TRUE;
}
