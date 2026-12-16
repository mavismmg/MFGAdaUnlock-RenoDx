// 1.13.1: ProcessHeapGuard freezes the other threads before it takes the heap's lock, and backs off while a
// frozen thread holds it.
#include <windows.h>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>
#include "../src/addons/mfgunlock/hook_lock.hpp"
#define CHECK(x) do { if (!(x)) { std::cerr << __LINE__ << ": " #x "\n"; std::abort(); } } while (false)

int main() {
  std::atomic<bool> stop{false};
  std::atomic<long long> work{0};
  std::vector<std::thread> workers;
  for (int i = 0; i < 4; ++i)
    workers.emplace_back([&] { while (!stop) { delete[] new char[64 + (work++ % 512)]; } });
  Sleep(50);

  {  // Busy allocating threads: frozen while the guard lives, running again after.
    mfgunlock::ProcessHeapGuard guard;
    CHECK(guard.locked);
    delete[] new char[1024];  // This thread still allocates.
    const auto before = work.load();
    Sleep(50);
    CHECK(work.load() == before);
  }
  auto before = work.load();
  Sleep(50);
  CHECK(work.load() > before);

  // A thread holding the heap for a while: the guard waits it out.
  HANDLE held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::thread holder([&] { HeapLock(GetProcessHeap()); SetEvent(held); Sleep(300); HeapUnlock(GetProcessHeap()); });
  WaitForSingleObject(held, INFINITE);
  {
    mfgunlock::ProcessHeapGuard guard;
    CHECK(guard.locked);
  }
  holder.join();

  // Held for longer than the guard waits (2 s after a failed probe): it gives up, and every thread runs again.
  ResetEvent(held);
  std::thread long_holder([&] { HeapLock(GetProcessHeap()); SetEvent(held); Sleep(3000); HeapUnlock(GetProcessHeap()); });
  WaitForSingleObject(held, INFINITE);
  {
    mfgunlock::ProcessHeapGuard guard(2, 50);
    CHECK(!guard.locked);
  }
  long_holder.join();
  before = work.load();
  Sleep(50);
  CHECK(work.load() > before);

  stop = true;
  for (auto& w : workers) w.join();
  CloseHandle(held);
  std::cout << "hook_lock ok\n";
}
