// SPDX-License-Identifier: MIT
// 1.12.2 (item 3): the live switch between NVIDIA's DLSS-G and XMX (live_switch.hpp): its steps from the
// game's slSetConstants, its readiness once per Present. Included by addon.cpp after addon_provider.inl,
// whose hooks it reads; not a standalone file.
#ifndef MFGUNLOCK_ADDON_FRAGMENTS
#error "addon_live_switch.inl is included only by addon.cpp"
#endif

namespace livedrive {
namespace ls = mfgunlock::liveswitch;
inline ls::Machine g_machine;

inline const char* TargetName(ls::Target target) { return target == ls::Target::kXmx ? "XeMFG DLSS-G" : "NVIDIA's DLSS-G"; }
inline void Log(const std::string& text, bool warning = false) {
  reshade::log::message(warning ? reshade::log::level::warning : reshade::log::level::info,
                        ("mfgunlock: live switch: " + text).c_str());
}
inline ls::Target Current() {
  return ls::XmxSelected(mfgunlock::xmx::generator::Enabled()) ? ls::Target::kXmx : ls::Target::kNvidia;
}
inline void Select(ls::Target target) {
  ls::g_selected.store(static_cast<int>(target), std::memory_order_release);
  if (target == ls::Target::kXmx) mfgunlock::xmx::generator::g_reset_history.store(true, std::memory_order_release);
}
// The next start begins where this one is now.
inline void Persist(ls::Target target) {
  mfgunlock::backend::SelectMode(target == ls::Target::kXmx ? mfgunlock::backend::Mode::Xmx
                                                            : mfgunlock::backend::Mode::DlssG);
}
inline ls::Block Blocked() {
  namespace fc = mfgunlock::framecount::internal;
  return ls::Check(ls::SettingOn(), mfgunlock::backend::active == mfgunlock::backend::Kind::XeMfg,
                   g_render_api.load(std::memory_order_relaxed) == DetectedRenderApi::kVulkan,
                   mfgunlock::xmx::generator::Preflight(), mfgunlock::xmx::preada::Admitted(), XmxSaveVramWanted(),
                   g_foreign_ngx_hook.load(std::memory_order_acquire),
                   g_xmx_core_hooks_installed.load(std::memory_order_acquire) &&
                       g_preset_hook_installed.load(std::memory_order_acquire),
                   // No feature alive: nothing to recreate, the choice only flips.
                   fc::g_game_options_valid.load(std::memory_order_acquire) ||
                       fc::g_game_options_old.load(std::memory_order_acquire) ||
                       g_nvidia_fg_live.load(std::memory_order_acquire) + g_xmx_handles_live.load(std::memory_order_acquire) == 0,
                   fc::g_game_options_valid.load(std::memory_order_acquire) || !fc::g_game_options_old.load(std::memory_order_acquire));
}
inline void Finish(ls::Outcome outcome) {
  ls::g_outcome.store(static_cast<int>(outcome), std::memory_order_release);
  ls::g_stage.store(static_cast<int>(g_machine.stage), std::memory_order_release);
}

// On NVIDIA's generator with XMX's handle released: XMX's copies go (xmx_generator.hpp FreeCopies), XeFG's
// context stays. Called only where XMX's Generate cannot run and the GPU is done with them.
inline void FreeXmxCopies(ls::Target now_on) {
  namespace gen = mfgunlock::xmx::generator;
  if (now_on == ls::Target::kXmx) {
    ls::g_xmx_freed_mib.store(-1, std::memory_order_release);
    return;
  }
  if (g_xmx_handles_live.load(std::memory_order_acquire) != 0 ||
      gen::g_last_generated_tick.load(std::memory_order_acquire) == 0)
    return;  // XMX never ran this session: nothing of it to free
  const uint64_t mib = (gen::FreeCopies() + (1u << 19)) >> 20;
  ls::g_xmx_freed_mib.store(static_cast<int>(mib), std::memory_order_release);
  Log("freed XeMFG DLSS-G's copies (" + std::to_string(mib) +
      " MiB); Intel's XeFG context stays in video memory until the game restarts, and a switch back reuses it.");
}
// Frame generation off in the game: its last frame must be over a second old before the GPU is surely done.
inline void FreeXmxCopiesIfIdle(ls::Target now_on) {
  const uint64_t last = mfgunlock::xmx::generator::g_last_generated_tick.load(std::memory_order_acquire);
  if (now_on == ls::Target::kNvidia && last != 0 && GetTickCount64() - last < 1000) return;
  FreeXmxCopies(now_on);
}

// Once per Present: why a switch cannot run, for the panel's next click.
inline void OnPresent() { ls::g_block.store(static_cast<int>(Blocked()), std::memory_order_release); }

// Once per slSetConstants of the game: the panel's request, and the run's next step.
inline void Step() {
  namespace fc = mfgunlock::framecount::internal;
  const ls::Block block = static_cast<ls::Block>(ls::g_block.load(std::memory_order_acquire));
  const int request = ls::g_request.exchange(-1, std::memory_order_acq_rel);
  if (request >= 0 && block == ls::Block::kNone) {
    const auto to = static_cast<ls::Target>(request);
    const auto from = Current();
    ls::g_last_target.store(request, std::memory_order_release);
    if (from == to) {
      Persist(to);
    } else if (!fc::g_game_fg_on.load(std::memory_order_acquire) &&
               g_nvidia_fg_live.load(std::memory_order_acquire) == 0 &&
               g_xmx_handles_live.load(std::memory_order_acquire) == 0) {
      // Frame generation is off in the game: its next On creates the feature with the new choice.
      Select(to);
      Persist(to);
      FreeXmxCopiesIfIdle(to);
      g_machine = ls::Machine{};
      g_machine.stage = ls::Stage::kDone;
      Finish(ls::Outcome::kSwitchedIdle);
      Log(std::string("frame generation is off in the game; it will use ") + TargetName(to) + " when it turns on.");
    } else if (ls::Begin(g_machine, from, to)) {
      ls::g_outcome.store(static_cast<int>(ls::Outcome::kNone), std::memory_order_release);
      Log(std::string("from ") + TargetName(from) + " to " + TargetName(to) + ".");
    }
  }
  if (g_machine.stage == ls::Stage::kIdle || g_machine.stage == ls::Stage::kDone || g_machine.stage == ls::Stage::kFailed)
    return;
  ls::Observed observed;
  observed.now = GetTickCount64();
  observed.features_live = g_nvidia_fg_live.load(std::memory_order_acquire) + g_xmx_handles_live.load(std::memory_order_acquire);
  observed.target_generated_ms = g_machine.target == ls::Target::kXmx
                                     ? mfgunlock::xmx::generator::g_last_generated_tick.load(std::memory_order_acquire)
                                     : g_nvidia_fg_evaluated_ms.load(std::memory_order_acquire);
  const ls::Action action = ls::Step(g_machine, observed);
  ls::g_stage.store(static_cast<int>(g_machine.stage), std::memory_order_release);
  switch (action) {
    case ls::Action::kSendOffAndFree: {
      fc::g_switch_hold.store(true, std::memory_order_release);
      const sl::Result result = fc::SwitchSendOffAndFree();
      if (result != sl::Result::eOk) {
        // Nothing flipped: frame generation back as it was.
        fc::g_switch_hold.store(false, std::memory_order_release);
        fc::SwitchSendOn();
        g_machine.stage = ls::Stage::kFailed;
        Finish(ls::Outcome::kCallFailed);
        Log("Streamline refused frame generation Off or the release (result " +
                std::to_string(static_cast<int>(result)) + "); nothing changed.",
            true);
      } else {
        Log("frame generation Off and released; waiting for NGX to let go of it.");
      }
      break;
    }
    case ls::Action::kFlipAndSendOn: {
      Select(g_machine.target);
      fc::g_switch_hold.store(false, std::memory_order_release);
      const sl::Result result = fc::SwitchSendOn();
      Log(std::string("released; ") + TargetName(g_machine.target) + " selected, frame generation On (result " +
          std::to_string(static_cast<int>(result)) + ").");
      break;
    }
    case ls::Action::kRestoreOn:
      fc::g_switch_hold.store(false, std::memory_order_release);
      fc::SwitchSendOn();
      Finish(g_machine.outcome);
      Persist(g_machine.target);
      Log(std::string("NGX kept frame generation's feature for ") + std::to_string(ls::kReleaseMs) +
              " ms; nothing changed now. " + TargetName(g_machine.target) + " is saved for the next start.",
          true);
      break;
    case ls::Action::kFinished:
      // On NVIDIA's generator now, confirmed by its frames: XMX's copies are no longer read.
      if (g_machine.outcome == ls::Outcome::kSwitched || g_machine.outcome == ls::Outcome::kRolledBack)
        FreeXmxCopies(g_machine.target);
      Finish(g_machine.outcome);
      if (g_machine.outcome == ls::Outcome::kSwitched) {
        Persist(g_machine.target);
        Log(std::string(TargetName(g_machine.target)) + " is generating frames; switched without a restart.");
      } else if (g_machine.outcome == ls::Outcome::kRolledBack) {
        Log(std::string(TargetName(g_machine.source)) + " generated no frame in " + std::to_string(ls::kConfirmMs) +
                " ms; back on " + TargetName(g_machine.target) + ".",
            true);
      } else {
        Log("neither generator produced frames after the switch; restart the game.", true);
      }
      break;
    default:
      break;
  }
}
}  // namespace livedrive

void LiveSwitchOnPresent() { livedrive::OnPresent(); }
void LiveSwitchStep() { livedrive::Step(); }
