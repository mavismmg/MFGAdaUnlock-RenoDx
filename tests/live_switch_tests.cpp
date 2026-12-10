// SPDX-License-Identifier: MIT
// 1.12.2 (item 3): the live switch between NVIDIA's DLSS-G and XMX (live_switch.hpp).
#include "../src/addons/mfgunlock/live_switch.hpp"

#include <cstdio>
#include <cstdlib>

namespace ls = mfgunlock::liveswitch;

static int failures = 0;
#define EXPECT(condition)                                                     \
  do {                                                                        \
    if (!(condition)) {                                                       \
      std::printf("FAILED line %d: %s\n", __LINE__, #condition);              \
      ++failures;                                                             \
    }                                                                         \
  } while (0)

static ls::Observed At(uint64_t now, int live, uint64_t generated = 0) {
  ls::Observed o;
  o.now = now;
  o.features_live = live;
  o.target_generated_ms = generated;
  return o;
}

int main() {
  // Why not: the first reason in order, and none when all is in place.
  EXPECT(ls::Check(false, false, false, true, false, true, false, true, true, true) == ls::Block::kSettingOff);
  EXPECT(ls::Check(true, true, false, true, false, true, false, true, true, true) == ls::Block::kXeMfgRunning);
  EXPECT(ls::Check(true, false, true, true, false, true, false, true, true, true) == ls::Block::kVulkan);
  EXPECT(ls::Check(true, false, false, true, true, true, false, true, true, true) == ls::Block::kRtx2030);
  EXPECT(ls::Check(true, false, false, false, false, true, false, true, true, true) == ls::Block::kXmxFiles);
  EXPECT(ls::Check(true, false, false, true, false, false, false, true, true, true) == ls::Block::kSaveVramOff);
  EXPECT(ls::Check(true, false, false, true, false, true, true, true, true, true) == ls::Block::kForeignNgx);
  EXPECT(ls::Check(true, false, false, true, false, true, false, false, true, true) == ls::Block::kHooks);
  EXPECT(ls::Check(true, false, false, true, false, true, false, true, false, true) == ls::Block::kNoGameOptions);
  EXPECT(ls::Check(true, false, false, true, false, true, false, true, true, false) == ls::Block::kOldStreamline);
  EXPECT(ls::Check(true, false, false, true, false, true, false, true, true, true) == ls::Block::kNone);

  // A run to the same generator does not start; a second run waits for the first.
  {
    ls::Machine m;
    EXPECT(!ls::Begin(m, ls::Target::kXmx, ls::Target::kXmx));
    EXPECT(ls::Begin(m, ls::Target::kNvidia, ls::Target::kXmx));
    EXPECT(!ls::Begin(m, ls::Target::kXmx, ls::Target::kNvidia));
  }

  // The usual run: Off and free, wait for the release, flip and On, confirm by a generated frame.
  {
    ls::Machine m;
    ls::Begin(m, ls::Target::kNvidia, ls::Target::kXmx);
    EXPECT(ls::Step(m, At(1000, 1)) == ls::Action::kSendOffAndFree);
    EXPECT(ls::Step(m, At(1016, 1)) == ls::Action::kNone);  // NVIDIA's feature still alive: never flip under it
    EXPECT(ls::Step(m, At(1100, 0)) == ls::Action::kFlipAndSendOn);
    EXPECT(ls::Step(m, At(1116, 1, 900)) == ls::Action::kNone);  // a frame from before the flip does not count
    EXPECT(ls::Step(m, At(1200, 1, 1200)) == ls::Action::kFinished);
    EXPECT(m.stage == ls::Stage::kDone && m.outcome == ls::Outcome::kSwitched && m.target == ls::Target::kXmx);
    EXPECT(ls::Begin(m, ls::Target::kXmx, ls::Target::kNvidia));  // a finished run allows the next
  }

  // The feature is never released: nothing flips, the previous generator goes On again.
  {
    ls::Machine m;
    ls::Begin(m, ls::Target::kXmx, ls::Target::kNvidia);
    EXPECT(ls::Step(m, At(0, 1)) == ls::Action::kSendOffAndFree);
    EXPECT(ls::Step(m, At(ls::kReleaseMs - 1, 1)) == ls::Action::kNone);
    EXPECT(ls::Step(m, At(ls::kReleaseMs, 1)) == ls::Action::kRestoreOn);
    EXPECT(m.stage == ls::Stage::kFailed && m.outcome == ls::Outcome::kReleaseTimeout);
  }

  // The new generator produces nothing: once, the same steps back; the old one confirms.
  {
    ls::Machine m;
    ls::Begin(m, ls::Target::kNvidia, ls::Target::kXmx);
    ls::Step(m, At(0, 1));
    EXPECT(ls::Step(m, At(10, 0)) == ls::Action::kFlipAndSendOn);
    EXPECT(ls::Step(m, At(10 + ls::kConfirmMs - 1, 1)) == ls::Action::kNone);
    EXPECT(ls::Step(m, At(10 + ls::kConfirmMs, 1)) == ls::Action::kSendOffAndFree);
    EXPECT(m.rolling_back && m.target == ls::Target::kNvidia && m.source == ls::Target::kXmx);
    const uint64_t back = 10 + ls::kConfirmMs;
    EXPECT(ls::Step(m, At(back + 20, 0)) == ls::Action::kFlipAndSendOn);
    EXPECT(ls::Step(m, At(back + 40, 1, back + 30)) == ls::Action::kFinished);
    EXPECT(m.stage == ls::Stage::kFailed && m.outcome == ls::Outcome::kRolledBack);
  }

  // Neither produces frames: it stops after the one rollback.
  {
    ls::Machine m;
    ls::Begin(m, ls::Target::kNvidia, ls::Target::kXmx);
    ls::Step(m, At(0, 1));
    ls::Step(m, At(1, 0));
    ls::Step(m, At(1 + ls::kConfirmMs, 1));
    ls::Step(m, At(2 + ls::kConfirmMs, 0));
    EXPECT(ls::Step(m, At(2 + 2 * ls::kConfirmMs, 1)) == ls::Action::kFinished);
    EXPECT(m.stage == ls::Stage::kFailed && m.outcome == ls::Outcome::kNoFrames);
    EXPECT(ls::Step(m, At(3 + 2 * ls::kConfirmMs, 1)) == ls::Action::kNone);
  }

  // The live choice: the start-up one until the first switch.
  ls::g_selected.store(-1);
  EXPECT(ls::XmxSelected(true) && !ls::XmxSelected(false));
  ls::g_selected.store(static_cast<int>(ls::Target::kNvidia));
  EXPECT(!ls::XmxSelected(true));
  ls::g_selected.store(static_cast<int>(ls::Target::kXmx));
  EXPECT(ls::XmxSelected(false));

  if (failures != 0) return EXIT_FAILURE;
  std::printf("live_switch_tests passed\n");
  return EXIT_SUCCESS;
}
