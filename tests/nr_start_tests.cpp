// SPDX-License-Identifier: MIT
// 2.1.0: DLSS 5's start on the Present route (nr_start.hpp): when it may start, that a fault while its own list is
// recorded comes back as a refusal, and that an object of the game's being destroyed is not taken.
#include <cstdlib>
#include <iostream>

#include "../src/addons/mfgunlock/nr_start.hpp"

#define CHECK(condition)                                                                          \
  do {                                                                                            \
    if (!(condition)) {                                                                           \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition << '\n';                \
      std::abort();                                                                               \
    }                                                                                             \
  } while (false)

using namespace mfgunlock::nr;

namespace {
struct Object : IUnknown {
  ULONG references = 1;
  int touched_after_death = 0;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
  ULONG STDMETHODCALLTYPE Release() override {
    if (references == 0) ++touched_after_death;
    return --references;
  }
};
int Read(volatile int* address) { return *address; }
}  // namespace

int main() {
  {  // The Witcher 3's log: NR started at the first Present. Now neither one Present nor a burst of them is enough.
    PresentWarmup warmup;
    CHECK(!warmup.Ready());
    for (int i = 0; i < 1000; ++i) warmup.Presented(100);
    CHECK(!warmup.Ready());
    warmup.Presented(100 + PresentWarmup::kMs - 1);
    CHECK(!warmup.Ready());
    warmup.Presented(100 + PresentWarmup::kMs);
    CHECK(warmup.Ready());
  }
  {  // A long load with a few Presents does not count as steady.
    PresentWarmup warmup;
    for (uint32_t i = 1; i < PresentWarmup::kFrames; ++i) warmup.Presented(i * 1000);
    CHECK(!warmup.Ready());
    warmup.Presented(200000);
    CHECK(warmup.Ready());
    warmup.Presented(0);
    CHECK(warmup.Ready());  // for the session
  }
  {  // A fault ends the work and is told; other work is not disturbed.
    int value = 7, seen = 0;
    const auto good = [&] { seen = Read(&value); };
    CHECK(Guarded(good) && seen == 7);
    const auto bad = [&] { seen = 1; seen = Read(reinterpret_cast<volatile int*>(16)); seen = 2; };
    CHECK(!Guarded(bad) && seen == 1);
    CHECK(Guarded(good) && seen == 7);
  }
  {  // Held: one reference each, given back once.
    Object object;
    {
      Held held = Held::Take(&object);
      CHECK(held && object.references == 2);
      Held copy = held;
      CHECK(object.references == 3);
      Held moved = std::move(copy);
      CHECK(!copy && object.references == 3);
      moved = {};
      CHECK(object.references == 2);
    }
    CHECK(object.references == 1);
    CHECK(!Held::Take(nullptr));
  }
  {  // Its last reference is gone: not taken, and never released a second time.
    Object dying;
    dying.references = 0;
    { CHECK(!Held::Take(&dying)); }
    CHECK(dying.references == 1 && dying.touched_after_death == 0);
  }
  std::cout << "nr_start: all checks passed\n";
}
