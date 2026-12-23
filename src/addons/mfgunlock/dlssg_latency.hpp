// SPDX-License-Identifier: MIT
#pragma once
#include "panel_ui.hpp"
#include "latency_marker_policy.hpp"
namespace mfgunlock::dlssglatency {
// The shared marker admission policy is tested, but does not establish safe
// activation of XeLL on NVIDIA's live queues. Never equate admission with SDK
// quiescence or with validation of replacing slReflexSleep.
inline constexpr bool XeLLRuntimeValidated=false;
inline void Draw() {
  static std::wstring preference=[] {
    wchar_t text[32]{};
    GetPrivateProfileStringW(L"DLSSG.Latency",L"Output",L"Reflex",text,32,(backend::Directory()/L"MFGAdaUnlock.ini").c_str());
    return std::wstring(text);
  }();
  // 1.13.1: a readout: Reflex is the only output there is, so there was nothing to choose in the list shown here before.
  ui::Card card("##dlssg_latency_route");
  ui::Readout("##dlssg_latency_current",T(Str::kActiveLatencyOutput_3ade),T(Str::kNvidiaReflex_dea0),
      T(Str::kPreservesTheGameSNative_8402),ui::Accent);
  if(_wcsicmp(preference.c_str(),L"Reflex")) ui::StatusChip(T(Str::kLatencyRouteUnavailable_u21),ui::Warning);
}
}
