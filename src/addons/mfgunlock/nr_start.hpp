// SPDX-License-Identifier: MIT
// 2.1.0: how DLSS 5 starts on the Present route without taking the game down (nr_runtime.hpp, addon_dlss5.inl).
// The Witcher 3 (RTX 5090, HDR, ReShade 6.8, 2026-12): NR started at the game's very first Present and the first pass of
// its first frame faulted inside NVIDIA's driver.
#pragma once
#include <windows.h>

#include <unknwn.h>

#include <atomic>
#include <cstdint>
#include <utility>

namespace mfgunlock::nr {

// The Present route starts NR only once the game presents steadily: its first Presents come while it still creates and
// destroys everything, and before its own upscaler or frame generation (NR's better routes) has run once.
// Counted whether DLSS 5 is on or off, so turning it on in play does not wait.
class PresentWarmup {
 public:
  static constexpr uint64_t kMs = 5000;
  static constexpr uint32_t kFrames = 120;
  // One Present at `now` (ms).
  void Presented(uint64_t now) noexcept {
    if (ready_.load(std::memory_order_relaxed)) return;
    uint64_t none = 0;
    first_.compare_exchange_strong(none, now ? now : 1, std::memory_order_relaxed);
    if (frames_.fetch_add(1, std::memory_order_relaxed) + 1 >= kFrames && now >= first_.load(std::memory_order_relaxed) + kMs)
      ready_.store(true, std::memory_order_release);
  }
  bool Ready() const noexcept { return ready_.load(std::memory_order_acquire); }

 private:
  std::atomic<uint64_t> first_{0};
  std::atomic<uint32_t> frames_{0};
  std::atomic_bool ready_{false};
};

// Runs `work`; false when it read or wrote memory that is not there. Only for work whose results can be thrown away
// whole: what it had open is left as it is, destructors included.
template <class Work>
bool Guarded(Work& work) {
  __try {
    work();
    return true;
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

// A reference to an object of the game's, taken while its destruction cannot finish (the caller holds the lock the
// destruction's notice takes). An object whose last reference is already gone is not taken, and not touched again.
class Held {
 public:
  Held() = default;
  Held(const Held& other) noexcept : object_(other.object_) {
    if (object_) object_->AddRef();
  }
  Held(Held&& other) noexcept : object_(std::exchange(other.object_, nullptr)) {}
  Held& operator=(Held other) noexcept {
    std::swap(object_, other.object_);
    return *this;
  }
  ~Held() {
    if (object_) object_->Release();
  }
  static Held Take(IUnknown* object) noexcept {
    Held held;
    if (object != nullptr && object->AddRef() > 1) held.object_ = object;
    return held;
  }
  explicit operator bool() const noexcept { return object_ != nullptr; }

 private:
  IUnknown* object_ = nullptr;
};

}  // namespace mfgunlock::nr
