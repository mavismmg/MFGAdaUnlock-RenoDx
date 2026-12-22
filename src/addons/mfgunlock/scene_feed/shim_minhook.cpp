// SPDX-License-Identifier: MIT
// The feed's MinHook calls (shim/rename.h).
#undef MH_CreateHook
#undef MH_EnableHook
#undef MH_DisableHook
#undef MH_RemoveHook
#undef MH_QueueEnableHook
#undef MH_ApplyQueued
#include "../hook_chain.hpp"
#include "../hook_lock.hpp"

#include <MinHook.h>

#include <map>

namespace {
std::mutex g_lock;
std::map<void*, void*> g_chained;  // the function asked for -> our detour that was hooked in its place

void* Target(void* target) {
  std::lock_guard guard(g_lock);
  const auto found = g_chained.find(target);
  return found == g_chained.end() ? target : found->second;
}
template <class Call>
MH_STATUS Patch(Call&& call) {
  std::lock_guard transaction(mfgunlock::HookTransactionLock());
  mfgunlock::ProcessHeapGuard heap;
  return call();
}
}  // namespace

extern "C" {
MH_STATUS WINAPI sf_MH_CreateHook(LPVOID target, LPVOID detour, LPVOID* original) {
  const MH_STATUS status = Patch([&] { return MH_CreateHook(target, detour, original); });
  if (status != MH_ERROR_ALREADY_CREATED) return status;
  void* const ours = mfgunlock::OwnDetour(target);
  if (ours == nullptr || ours == detour) return status;
  const MH_STATUS chained = Patch([&] { return MH_CreateHook(ours, detour, original); });
  if (chained != MH_OK) return status;
  std::lock_guard guard(g_lock);
  g_chained[target] = ours;
  return MH_OK;
}
MH_STATUS WINAPI sf_MH_EnableHook(LPVOID target) {
  void* const at = Target(target);
  return Patch([&] { return MH_EnableHook(at); });
}
MH_STATUS WINAPI sf_MH_DisableHook(LPVOID target) {
  void* const at = Target(target);
  return Patch([&] { return MH_DisableHook(at); });
}
MH_STATUS WINAPI sf_MH_RemoveHook(LPVOID target) {
  void* const at = Target(target);
  const MH_STATUS status = Patch([&] { return MH_RemoveHook(at); });
  if (at != target) {
    std::lock_guard guard(g_lock);
    g_chained.erase(target);
  }
  return status;
}
MH_STATUS WINAPI sf_MH_QueueEnableHook(LPVOID target) { return MH_QueueEnableHook(Target(target)); }
MH_STATUS WINAPI sf_MH_ApplyQueued() {
  return Patch([] { return MH_ApplyQueued(); });
}
}
