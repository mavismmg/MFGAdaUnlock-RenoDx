// SPDX-License-Identifier: MIT
#pragma once
// 2.0.0: what "Games without frame generation" shows for a game without DLSS (scene_feed/feed_host.hpp). Drawn by the
// DLSS-G page (overlay_page_general.inl) and the XeMFG page (xemfg/native_panel.cpp).
#include <cstdio>
#include <cstring>

#include "advanced_settings.hpp"
#include "panel_ui.hpp"
#include "scene_feed/feed_host.hpp"

namespace mfgunlock::ui::feed {
// `dlssg`: NVIDIA's generator or XeMFG DLSS-G; the XeMFG CUDA backend generates frames only.
// False: the feed does not serve this game and has nothing to say, so the caller shows its own status.
// `hosted`: MFG Unlock's Streamline already serves this game's DLSS, so files of the game's say nothing.
inline const scenefeed::Status& Current() {
  static ULONGLONG read_ms = 0;
  static scenefeed::Status status;
  if (const ULONGLONG now = GetTickCount64(); read_ms == 0 || now - read_ms >= 250) {
    status = scenefeed::Read();
    read_ms = now;
  }
  return status;
}
// 2.0.0: how the game is served, for the callers' "Technical details".
inline void Details() {
  const auto& s = Current();
  if (!s.wanted) return;
  Readout("##add_fg_route", T(Str::kRoute_p9), T(Str::kFeedRoute_e28), T(Str::kFeedRouteDesc_e29));
  if (!s.dlssg_seat && !s.xemfg_seat) return;
  static constexpr Str kVectors[]{Str::kFeedVectorsNone_e10, Str::kFeedVectorsGame_e11, Str::kFeedVectorsUpscaler_e12,
                                  Str::kFeedVectorsCamera_e13, Str::kFeedVectorsZero_e14};
  Readout("##feed_data", T(Str::kFeedData_e5), s.inputs != nullptr && s.inputs[0] != '\0' ? s.inputs : T(Str::kFeedObserved_e7),
          T(Str::kFeedDataDesc_e6));
  Readout("##feed_vectors", T(Str::kFeedVectors_e8), T(kVectors[s.motion >= 0 && s.motion <= 4 ? s.motion : 0]),
          T(Str::kFeedVectorsDesc_e9));
}
inline bool Draw(bool dlssg, bool hosted = false) {
  const auto& s = Current();
  char line[768];
  if (!s.wanted) {
    if (std::strcmp(s.refusal, "anti_cheat") == 0) {
      StatusChip(T(Str::kFeedAntiCheat_e4), Warning);
      return true;
    }
    if (hosted || s.refusal_file[0] == '\0' || std::strcmp(s.refusal, "game_inputs_on_disk") == 0) return false;
    std::snprintf(line, sizeof(line), T(Str::kFeedOwnFiles_e34), s.refusal_file);
    StatusChip(line, Warning);
    return true;
  }
  const bool seated = s.dlssg_seat || s.xemfg_seat;
  if (seated && s.feeding && s.generation_off) {
    StatusChip(T(Str::kFeedGenerationOff_v2), Muted);
  } else if (seated && s.feeding) {
    StatusChip(T(Str::kFeedActive_e1), Accent);
  } else if (seated) {
    StatusChip(T(Str::kFeedLooking_e2), Warning);
  } else if (s.seat_why != nullptr && s.seat_why[0] != '\0') {
    std::snprintf(line, sizeof(line), T(Str::kFeedNoGenerator_e3), s.start_why[0] != '\0' ? s.start_why : s.seat_why);
    StatusChip(line, Danger);
  } else {
    StatusChip(T(Str::kHostWaitingSwapchain_h1h), Warning);
  }
  if (seated && s.depth_empty) StatusChip(T(Str::kFeedFlat_e33), Muted);
  if (scenefeed::Fp16Refused()) StatusChip(T(Str::kHostFp16Hdr_s7), Danger);
  // These apply while playing: the feed reads them again.
  const bool changed = advanced::Changed();
  if (s.speed_fps != 0 && s.speed_mod[0] == '\0') {  // a game whose physics follow its frame rate (Fallout 4)
    std::snprintf(line, sizeof(line), T(Str::kFeedGameSpeed_e19), s.speed_fps);
    ImGui::PushID("feed_speed");
    Setting("##toggle_row", line, T(Str::kFeedGameSpeedDesc_e32), [&] {
      bool value = advanced::Current(advanced::kFeedGameSpeed) != L"0";
      if (Toggle("##toggle", value)) advanced::Store(advanced::kFeedGameSpeed, value ? L"1" : L"0");
    });
    ImGui::PopID();
    advanced::Changed() = changed;
  }
  if (!dlssg) return true;
  // 2.1.0: off leaves DLSS or DLAA alone.
  ImGui::PushID("feed_generation");
  Setting("##toggle_row", T(Str::kFrameGeneration_83ac), T(Str::kFeedGenerationDesc_v1), [&] {
    bool value = advanced::Current(advanced::kFeedGeneration) != L"0";
    if (Toggle("##toggle", value)) advanced::Store(advanced::kFeedGeneration, value ? L"1" : L"0");
  });
  ImGui::PopID();
  const bool on = advanced::Current(advanced::kFeedDlss) != L"0";
  ImGui::PushID("feed_dlss");
  Setting("##toggle_row", T(Str::kFeedDlss_e15), T(Str::kFeedDlssDesc_e16), [&] {
    bool value = on;
    if (Toggle("##toggle", value)) advanced::Store(advanced::kFeedDlss, value ? L"1" : L"0");
  });
  ImGui::PopID();
  if (on) {
    // The modes only where the engine takes a size from the feed: anywhere else picking one changes nothing.
    if (!s.game_sets_resolution && !s.depth_empty) {
      if (s.engine_resolution) advanced::DrawOption(advanced::kFeedDlssMode);
      else if (s.feeding && s.resolution_why[0] != '\0') Description(T(Str::kFeedNoModes_e37));
    }
    if (s.dlss_running) {
      if (s.render_width == s.output_width && s.render_height == s.output_height)
        std::snprintf(line, sizeof(line), T(Str::kFeedDlaaRunning_e25), s.output_width, s.output_height);
      else
        std::snprintf(line, sizeof(line), T(Str::kFeedDlssRunning_e24), s.render_width, s.render_height, s.output_width, s.output_height);
      StatusChip(line, Accent);
    } else if (std::strncmp(s.dlss_why, "missing_", 8) == 0) {
      StatusChip(T(Str::kFeedDlssFiles_e27), Warning);
    } else if (seated && s.feeding && std::strcmp(s.dlss_why, "depth_size") == 0) {
      StatusChip(T(Str::kFeedSpatial_u49), Warning);  // the scene is smaller than the picture it was given
    } else if (seated && s.feeding && s.dlss_why[0] != '\0') {
      std::snprintf(line, sizeof(line), T(Str::kFeedDlssNot_e26), s.dlss_why);
      StatusChip(line, Warning);
    }
  }
  advanced::Changed() = changed;
  return true;
}
}  // namespace mfgunlock::ui::feed
