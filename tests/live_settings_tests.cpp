// SPDX-License-Identifier: MIT
// 1.13.1: the frame generation preset changed while the game runs (live_settings.hpp).
#include "../src/addons/mfgunlock/live_settings.hpp"

#include <cstdio>

namespace lv = mfgunlock::livesettings;
static int failures = 0;
#define EXPECT(condition)                                        \
  do {                                                           \
    if (!(condition)) {                                          \
      std::printf("FAILED line %d: %s\n", __LINE__, #condition); \
      ++failures;                                                \
    }                                                            \
  } while (0)

int main() {
  using lv::Action;
  using lv::Stage;
  lv::Observed running;
  running.now = 1000;
  running.differs = running.supported = running.configured = running.fg_on = true;

  {  // Nothing to do: the same preset, or a provider that is not recognized.
    lv::Machine m;
    auto o = running;
    o.differs = false;
    EXPECT(lv::Step(m, o) == Action::kNone);
    o = running;
    o.supported = false;
    EXPECT(lv::Step(m, o) == Action::kNone && m.stage == Stage::kIdle);
  }
  {  // Before the first feature: no frame generation is turned off.
    lv::Machine m;
    auto o = running;
    o.configured = false;
    EXPECT(lv::Step(m, o) == Action::kLatch && m.stage == Stage::kIdle);
  }
  {  // Off in the game: waits for its next On.
    lv::Machine m;
    auto o = running;
    o.fg_on = false;
    EXPECT(lv::Step(m, o) == Action::kNone && m.stage == Stage::kIdle);
    EXPECT(lv::Step(m, running) == Action::kSendOffAndFree);
  }
  {  // The whole run.
    lv::Machine m;
    auto o = running;
    EXPECT(lv::Step(m, o) == Action::kSendOffAndFree && m.stage == Stage::kReleasing);
    o.now += 100;
    EXPECT(lv::Step(m, o) == Action::kNone);
    o.released = true;
    EXPECT(lv::Step(m, o) == Action::kLatchAndSendOn && m.stage == Stage::kConfirming);
    o.now += 100;
    EXPECT(lv::Step(m, o) == Action::kNone);
    o.read = true;
    EXPECT(lv::Step(m, o) == Action::kFinished && m.stage == Stage::kIdle);
  }
  {  // Never emptied under a feature that stays.
    lv::Machine m;
    auto o = running;
    lv::Step(m, o);
    o.now += lv::kReleaseMs - 1;
    EXPECT(lv::Step(m, o) == Action::kNone);
    o.now += 1;
    EXPECT(lv::Step(m, o) == Action::kGiveUp && m.stage == Stage::kIdle);
  }
  {  // The choice went back while it waited.
    lv::Machine m;
    auto o = running;
    lv::Step(m, o);
    o.differs = false;
    o.released = true;
    EXPECT(lv::Step(m, o) == Action::kRestoreOn && m.stage == Stage::kIdle);
  }
  {  // Not read: a restart. The time does not count while the game has frame generation off.
    lv::Machine m;
    auto o = running;
    lv::Step(m, o);
    o.released = true;
    lv::Step(m, o);
    o.fg_on = false;
    o.now += lv::kConfirmMs * 3;
    EXPECT(lv::Step(m, o) == Action::kNone);
    o.fg_on = true;
    o.now += lv::kConfirmMs - 1;
    EXPECT(lv::Step(m, o) == Action::kNone);
    o.now += 1;
    EXPECT(lv::Step(m, o) == Action::kNotRead && m.stage == Stage::kIdle);
  }
  std::printf(failures ? "%d failure(s)\n" : "live_settings: ok\n", failures);
  return failures ? 1 : 0;
}
