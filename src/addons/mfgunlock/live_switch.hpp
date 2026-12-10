// SPDX-License-Identifier: MIT
#pragma once
// 1.12.2 (item 3): switching frame generation between NVIDIA's DLSS-G and XMX without a restart.
//
// Both run inside the game's own Streamline: which one generates is decided when Streamline creates the
// DLSS-G feature through NGX (addon_provider.inl hands back XMX's own handle, or lets NVIDIA's runtime
// create its feature). So a switch makes Streamline create that feature again:
//   1. frame generation Off through the game's slDLSSGSetOptions, and slFreeResources for DLSS-G, while the
//      game's own On calls are held Off (framecount.hpp);
//   2. once no frame generation feature is alive (NGX released it: nothing of it is left on the GPU),
//      the choice flips and the game's last options are sent On again;
//   3. the new generator must produce a frame within kConfirmMs; if it does not, the same steps go back to
//      the previous generator (once), and the panel says what happened.
// XeMFG (XeFG presents through its own swap chain) and Vulkan keep the restart. [DLSSG] LiveSwitch=1
// turns this on; off by default. JaviEM's GPL code was read for the approach only; nothing is copied.
//
// Step() and Check() are pure (tests/live_switch_tests.cpp); the addon runs Step() from the game's
// slSetConstants, where Streamline expects its calls, and Check() once per Present (addon_live_switch.inl).
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>

namespace mfgunlock::liveswitch {

enum class Target : int { kNvidia = 0, kXmx = 1 };

// Why a live switch cannot run here; the choice is then saved for the next start, as before.
enum class Block : int {
  kNone = 0,
  kSettingOff,         // [DLSSG] LiveSwitch=0
  kXeMfgRunning,       // the XeMFG backend started: XeFG owns presentation
  kVulkan,             // Vulkan: XMX there is another provider (native_vulkan.cpp)
  kXmxFiles,           // libxess_fg.dll 1.3.1.78 or libxell.dll missing
  kRtx2030,            // RTX 20/30: NVIDIA's generator there is MFG Unlock's own preparation (xmx_preada.hpp)
  kForeignNgx,         // another module hooks NGX: XMX cannot stand in at CreateFeature
  kSaveVramOff,        // [DLSSG] XmxSaveVram=0: XMX then hooks NVIDIA's generator, which cannot come back
  kNoGameOptions,      // frame generation runs, but not from the game's own slDLSSGSetOptions (Add frame generation, forced DLSS-G)
  kOldStreamline,      // the game's DLSSGOptions are older than the version this copy knows
  kHooks,              // NGX's hooks are not in yet
};

constexpr Block Check(bool setting, bool xemfg_running, bool vulkan, bool xmx_files, bool rtx_20_30,
                      bool save_vram, bool foreign_ngx, bool hooks_ready, bool game_options, bool options_current) {
  if (!setting) return Block::kSettingOff;
  if (xemfg_running) return Block::kXeMfgRunning;
  if (vulkan) return Block::kVulkan;
  if (rtx_20_30) return Block::kRtx2030;
  if (!xmx_files) return Block::kXmxFiles;
  if (!save_vram) return Block::kSaveVramOff;
  if (foreign_ngx) return Block::kForeignNgx;
  if (!hooks_ready) return Block::kHooks;
  if (!game_options) return Block::kNoGameOptions;
  if (!options_current) return Block::kOldStreamline;
  return Block::kNone;
}

enum class Stage : int { kIdle = 0, kStart, kReleasing, kConfirming, kDone, kFailed };
enum class Outcome : int {
  kNone = 0,
  kSwitched,        // the new generator produced frames
  kSwitchedIdle,    // frame generation was off in the game: the next time it turns on uses the new one
  kReleaseTimeout,  // Streamline kept its feature: nothing changed, the choice is saved for the next start
  kRolledBack,      // the new generator produced nothing: back on the previous one
  kNoFrames,        // neither produced frames after the rollback
  kCallFailed,      // slDLSSGSetOptions or slFreeResources refused the Off
};

inline constexpr uint64_t kReleaseMs = 3000;   // NGX releases the feature within a few frames
inline constexpr uint64_t kConfirmMs = 10000;  // the first generated frame (XeFG's context, NVIDIA's feature)

enum class Action : int {
  kNone = 0,
  kSendOffAndFree,  // hold the game's On calls, send Off, free DLSS-G's resources
  kFlipAndSendOn,   // the choice becomes `target`, the game's options go On again
  kRestoreOn,       // nothing flipped: the game's options On again with the same choice
  kFinished,        // `outcome` says how
};

struct Machine {
  Stage stage = Stage::kIdle;
  Target target = Target::kNvidia;  // where this run is going
  Target source = Target::kNvidia;  // where it came from
  uint64_t since = 0;
  bool rolling_back = false;
  Outcome outcome = Outcome::kNone;
};

// What the addon sees this frame.
struct Observed {
  uint64_t now = 0;
  int features_live = 0;            // frame generation features NGX has alive (NVIDIA's and XMX's)
  uint64_t target_generated_ms = 0; // the last frame the target generator produced (0: none yet)
};

constexpr bool Begin(Machine& m, Target from, Target to) {
  if (m.stage != Stage::kIdle && m.stage != Stage::kDone && m.stage != Stage::kFailed) return false;
  if (from == to) return false;
  m = Machine{};
  m.stage = Stage::kStart;
  m.source = from;
  m.target = to;
  return true;
}

constexpr Action Step(Machine& m, const Observed& o) {
  switch (m.stage) {
    case Stage::kStart:
      m.stage = Stage::kReleasing;
      m.since = o.now;
      return Action::kSendOffAndFree;
    case Stage::kReleasing:
      if (o.features_live == 0) {
        m.stage = Stage::kConfirming;
        m.since = o.now;
        return Action::kFlipAndSendOn;
      }
      if (o.now - m.since < kReleaseMs) return Action::kNone;
      // Never flip under a live feature: Streamline would keep using it.
      m.outcome = m.rolling_back ? Outcome::kNoFrames : Outcome::kReleaseTimeout;
      m.stage = Stage::kFailed;
      return Action::kRestoreOn;
    case Stage::kConfirming:
      if (o.target_generated_ms > m.since) {
        m.outcome = m.rolling_back ? Outcome::kRolledBack : Outcome::kSwitched;
        m.stage = m.rolling_back ? Stage::kFailed : Stage::kDone;
        return Action::kFinished;
      }
      if (o.now - m.since < kConfirmMs) return Action::kNone;
      if (m.rolling_back) {
        m.outcome = Outcome::kNoFrames;
        m.stage = Stage::kFailed;
        return Action::kFinished;
      }
      // Once: the same steps back to the generator that worked.
      m.rolling_back = true;
      {
        const Target back = m.source;
        m.source = m.target;
        m.target = back;
      }
      m.stage = Stage::kReleasing;
      m.since = o.now;
      return Action::kSendOffAndFree;
    default:
      return Action::kNone;
  }
}

// ---- Shared between the panel (panel_ui.hpp) and the addon (addon_live_switch.inl) ----
inline bool SettingOn() {
  static const bool on = [] {
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (n == 0 || n >= path.size()) return false;
    path.resize(n);
    const auto ini = std::filesystem::path(path).parent_path() / L"MFGAdaUnlock.ini";
    return GetPrivateProfileIntW(L"DLSSG", L"LiveSwitch", 0, ini.c_str()) == 1;
  }();
  return on;
}
// The generator in use: -1 until the first live switch (then the start-up choice holds), 0 NVIDIA, 1 XMX.
inline std::atomic<int> g_selected{-1};
inline bool XmxSelected(bool at_startup) {
  const int selected = g_selected.load(std::memory_order_acquire);
  return selected < 0 ? at_startup : selected == static_cast<int>(Target::kXmx);
}
// The panel's request (a Target), taken by the next Present; -1: none.
inline std::atomic<int> g_request{-1};
// For the panel: why not, where a run is, how the last one ended, and where it went.
inline std::atomic<int> g_block{static_cast<int>(Block::kSettingOff)};
inline std::atomic<int> g_stage{static_cast<int>(Stage::kIdle)};
inline std::atomic<int> g_outcome{static_cast<int>(Outcome::kNone)};
inline std::atomic<int> g_last_target{-1};
// After a switch that ends on NVIDIA's DLSS-G while XMX ran this session: the MiB of XMX's copies freed;
// XeFG's own context stays until a restart, which the panel says. -1: not the case.
inline std::atomic<int> g_xmx_freed_mib{-1};

}  // namespace mfgunlock::liveswitch
