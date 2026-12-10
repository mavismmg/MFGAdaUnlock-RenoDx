// SPDX-License-Identifier: MIT
#pragma once
#include <windows.h>
#include <cstdint>
namespace mfgunlock::xemfg {
void AttachModel(HMODULE module);
bool EnsureModel();
namespace native {
struct Status {
  bool factoryHook{}, streamline{}, output{}, xell{}, inputs{}, enabled{};
  uint32_t multiplier{4}, frames{}, rejected{};
  uint32_t submitted{1};
  uint32_t lateSubmitEnds{};
  int32_t sdkResult{};
  uint64_t outputPresents{};
  char detail[256]{"Waiting for a D3D12 device"};
};
void Attach(HMODULE module);
void Draw();
// 1.12.2 (item 4): the floating window's sidebar chooses the page, so the panel draws no tabs of its own:
// 0 General, 1 Quality, 2 Latency, 3 DLSS 5, 4 Diagnostics; -1 (ReShade's menu): its own tabs.
void SetPage(int page);
// Drawn at the top of the Diagnostics page (the standalone's install card), or nullptr.
void SetDiagnosticsHeader(void (*draw)());
// The colour space (reshade::api::color_space) XeMFG's final runtime was given, or -1: another runtime, or
// none known yet (the game never set one on the output).
int FinalColorSpace(const void* runtime) noexcept;
Status Snapshot();
// Called outside the loader by ReShade's D3D12 device event, or the harness.
bool Install();
// Export hooks only: safe to capture a mapped interposer during addon attach.
void CaptureStreamlineStartup();
bool OwnsPresentationHooks() noexcept;
void AdmitMissingDlssgPlugin();
const char* PresentationNotOwned();
bool StreamlineStopping() noexcept;
}
}
