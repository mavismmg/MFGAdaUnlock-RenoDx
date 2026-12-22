// SPDX-License-Identifier: MIT
#pragma once
// 1.13.1: what "Games without frame generation" shows for a game without DLSS (scene_feed/feed_host.hpp). Drawn by the
// DLSS-G page (overlay_page_general.inl) and the XeMFG page (xemfg/native_panel.cpp).
#include <cstdio>
#include <cstring>

#include "advanced_settings.hpp"
#include "panel_ui.hpp"
#include "scene_feed/feed_host.hpp"

namespace mfgunlock::ui::feed {
// `dlssg`: NVIDIA's generator or XeMFG DLSS-G; the XeMFG CUDA backend generates frames only.
// False: the feed does not serve this game and has nothing to say, so the caller shows its own status.
inline bool Draw(bool dlssg) {
  static ULONGLONG read_ms = 0;
  static scenefeed::Status status;
  if (const ULONGLONG now = GetTickCount64(); read_ms == 0 || now - read_ms >= 250) {
    status = scenefeed::Read();
    read_ms = now;
  }
  const auto& s = status;
  char line[768];
  if (!s.wanted) {
    if (std::strcmp(s.refusal, "anti_cheat") != 0) return false;
    StatusChip(T(Str::kFeedAntiCheat_e4), Warning);
    return true;
  }
  const bool seated = s.dlssg_seat || s.xemfg_seat;
  if (seated && s.feeding) {
    StatusChip(T(Str::kFeedActive_e1), Accent);
  } else if (seated) {
    StatusChip(T(Str::kFeedLooking_e2), Warning);
  } else if (s.seat_why != nullptr && s.seat_why[0] != '\0') {
    std::snprintf(line, sizeof(line), T(Str::kFeedNoGenerator_e3), s.seat_why);
    StatusChip(line, Danger);
  } else {
    StatusChip(T(Str::kHostWaitingSwapchain_h1h), Warning);
  }
  if (scenefeed::Fp16Refused()) StatusChip(T(Str::kHostFp16Hdr_s7), Danger);
  Readout("##add_fg_route", T(Str::kRoute_p9), T(Str::kFeedRoute_e28), T(Str::kFeedRouteDesc_e29));
  if (seated) {
    static constexpr Str kVectors[]{Str::kFeedVectorsNone_e10, Str::kFeedVectorsGame_e11, Str::kFeedVectorsUpscaler_e12,
                                    Str::kFeedVectorsCamera_e13, Str::kFeedVectorsZero_e14};
    Readout("##feed_data", T(Str::kFeedData_e5), s.inputs != nullptr && s.inputs[0] != '\0' ? s.inputs : T(Str::kFeedObserved_e7),
            T(Str::kFeedDataDesc_e6));
    Readout("##feed_vectors", T(Str::kFeedVectors_e8), T(kVectors[s.motion >= 0 && s.motion <= 4 ? s.motion : 0]),
            T(Str::kFeedVectorsDesc_e9));
  }
  if (!dlssg) return true;
  // Both apply while playing: the feed reads them again.
  const bool changed = advanced::Changed();
  const bool on = advanced::Current(advanced::kFeedDlss) != L"0";
  ImGui::PushID("feed_dlss");
  Setting("##toggle_row", T(Str::kFeedDlss_e15), T(Str::kFeedDlssDesc_e16), [&] {
    bool value = on;
    if (Toggle("##toggle", value)) advanced::Store(advanced::kFeedDlss, value ? L"1" : L"0");
  });
  ImGui::PopID();
  if (on) {
    if (!s.game_sets_resolution) advanced::DrawOption(advanced::kFeedDlssMode);
    if (s.dlss_running) {
      if (s.render_width == s.output_width && s.render_height == s.output_height)
        std::snprintf(line, sizeof(line), T(Str::kFeedDlaaRunning_e25), s.output_width, s.output_height);
      else
        std::snprintf(line, sizeof(line), T(Str::kFeedDlssRunning_e24), s.render_width, s.render_height, s.output_width, s.output_height);
      StatusChip(line, Accent);
    } else if (std::strncmp(s.dlss_why, "missing_", 8) == 0) {
      StatusChip(T(Str::kFeedDlssFiles_e27), Warning);
    } else if (seated && s.feeding && s.dlss_why[0] != '\0') {
      std::snprintf(line, sizeof(line), T(Str::kFeedDlssNot_e26), s.dlss_why);
      StatusChip(line, Warning);
    }
  }
  advanced::Changed() = changed;
  return true;
}
}  // namespace mfgunlock::ui::feed
