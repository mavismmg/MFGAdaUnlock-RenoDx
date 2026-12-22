// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: NVIDIA's frame generation settings changed while the game runs: the pure steps
// (tests/live_settings_tests.cpp). addon_live_settings.inl runs them from the game's slSetConstants.
//
// The preset. NVIDIA's provider reads it once, into a configuration all its frame generation features copy. A
// change makes Streamline create the feature again, as the live switch does (live_switch.hpp):
//   1. frame generation Off and its resources freed, the game's own On calls held Off;
//   2. once the feature is gone, the provider's configuration is emptied and the game's options go On again;
//   3. the provider must read the new preset within kConfirmMs.
// Whatever is not recognized, or does not finish, keeps the restart the setting always had.
//
// The approach and the decoders (xemfg/vendor/dlssg) are dashdogy/MFG-Unlocker's (MIT).
#include <atomic>
#include <cstdint>

namespace mfgunlock::livesettings {

enum class Stage : int { kIdle = 0, kReleasing, kConfirming };
enum class Action : int {
  kNone = 0,
  kLatch,           // nothing holds the old preset: the next creation reads the new one
  kSendOffAndFree,  // hold the game's On calls, send Off, free DLSS-G's resources
  kLatchAndSendOn,  // released: empty the configuration, the game's options On again
  kRestoreOn,       // the choice went back to the one in use: the game's options On again
  kGiveUp,          // the feature stayed: the game's options On again, and a restart applies the choice
  kFinished,        // the provider read the new preset
  kNotRead,         // it never read it: a restart applies the choice
};

inline constexpr uint64_t kReleaseMs = 4000;
inline constexpr uint64_t kConfirmMs = 10000;
// Without NGX's own record of the feature: this long without an evaluation after the Off.
inline constexpr uint64_t kQuietMs = 500;

struct Observed {
  uint64_t now = 0;
  bool differs = false;     // the panel's preset is not the one in use
  bool supported = false;   // this provider's configuration is recognized and nothing else owns the feature
  bool configured = false;  // the provider holds a configuration already
  bool fg_on = false;       // the game has frame generation on and its options are known
  bool released = false;    // the feature is gone
  bool read = false;        // the provider read its configuration since the latch
};

struct Machine {
  Stage stage = Stage::kIdle;
  uint64_t since = 0;
};

constexpr Action Step(Machine& m, const Observed& o) {
  switch (m.stage) {
    case Stage::kIdle:
      if (!o.differs || !o.supported) return Action::kNone;
      if (!o.configured) return Action::kLatch;
      if (!o.fg_on) return Action::kNone;  // the game's next On starts it
      m.stage = Stage::kReleasing;
      m.since = o.now;
      return Action::kSendOffAndFree;
    case Stage::kReleasing:
      if (!o.differs) {
        m.stage = Stage::kIdle;
        return Action::kRestoreOn;
      }
      if (o.released) {
        m.stage = Stage::kConfirming;
        m.since = o.now;
        return Action::kLatchAndSendOn;
      }
      if (o.now - m.since < kReleaseMs) return Action::kNone;
      m.stage = Stage::kIdle;
      return Action::kGiveUp;
    case Stage::kConfirming:
      if (o.read) {
        m.stage = Stage::kIdle;
        return Action::kFinished;
      }
      if (!o.fg_on) {  // turned off meanwhile: the time counts from its next On
        m.since = o.now;
        return Action::kNone;
      }
      if (o.now - m.since < kConfirmMs) return Action::kNone;
      m.stage = Stage::kIdle;
      return Action::kNotRead;
  }
  return Action::kNone;
}

// ---- For the panel ----
// A change of the preset, or of the Dynamic MFG ceiling, that this session could not take.
inline std::atomic_bool g_preset_needs_restart{false};
inline std::atomic_bool g_ceiling_needs_restart{false};
}  // namespace mfgunlock::livesettings
