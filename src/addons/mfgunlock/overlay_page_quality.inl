// SPDX-License-Identifier: MIT
// 1.10.0 (plan 4.3): the Quality page of the MFG Unlock panel. Included inside
// OnRegisterOverlay (addon_overlay.inl) after its locals; not a standalone file.
#ifndef MFGUNLOCK_ADDON_FRAGMENTS
#error "overlay page files are included only by addon_overlay.inl"
#endif

  if (page == UiPage::Quality) {
    // 1.12.2: three groups -- NVIDIA's DLSS presets, which Streamline the game loads, and the
    // frame generation image quality settings.
    // 1.13.1: one row per setting and its state under it, the full width of the card, as on General. A preset
    // that does nothing in this game is locked, with the reason.
    namespace ui = mfgunlock::ui;
    ui::Section(T(Str::kDlssPresets_n128), T(Str::kDlssPresetsDesc_n129));
    {
    ui::Card presets_card("##dlss_presets_card");
#if defined(MFGUNLOCK_NATIVE_XEMFG)
    const bool feed_serves = mfgunlock::scenefeed::Wanted();  // DLSS in this game is MFG Unlock's own
#else
    constexpr bool feed_serves = false;
#endif
    const auto game_preset_text = [](uint32_t preset) -> std::string {
      if (preset == 0 || preset > 26) return T(Str::kTheGameSPresetDlss_4f47);
      char text[128];
      std::snprintf(text, sizeof(text), T(Str::kGamePresetLetter_u6), static_cast<char>('A' + preset - 1));
      return text;
    };
    // 1.6 (plan B): DLSS Super Resolution preset, applied during play.
    {
      namespace preset = mfgunlock::dlsspreset;
      const char* kPresets[] = {T(Str::kGameDefault_d21e), T(Str::kPresetJ_4650), T(Str::kPresetK_47e3), T(Str::kPresetL_4fc2), T(Str::kPresetM_5155)};
      constexpr uint32_t kValues[] = {0, static_cast<uint32_t>(sl::DLSSPreset::ePresetJ),
          static_cast<uint32_t>(sl::DLSSPreset::ePresetK), static_cast<uint32_t>(sl::DLSSPreset::ePresetL),
          static_cast<uint32_t>(sl::DLSSPreset::ePresetM)};
      const uint32_t selected = preset::g_selected.load(std::memory_order_relaxed);
      int index = 0;
      for (int i = 0; i < static_cast<int>(std::size(kValues)); ++i)
        if (kValues[i] == selected) index = i;
      const auto status = static_cast<preset::Status>(preset::g_status.load(std::memory_order_relaxed));
      const char* locked = nullptr;
#if defined(MFGUNLOCK_NATIVE_XEMFG)
      if (feed_serves && mfgunlock::ui::advanced::Current(mfgunlock::ui::advanced::kFeedDlss) == L"0")
        locked = T(Str::kSrFeedOff_u5);
#endif
      std::string summary;
      ImVec4 color = ui::Muted;
      if (mfgunlock::drsoverride::g_ngx_presets[0].AppWins()) {
        // The model read the NVIDIA app's preset when it started; the panel's is answered from the next start.
        summary = T(Str::kNvidiaAppPreset_u1);
        if (selected != 0) color = ui::Warning;
      } else if (!preset::g_wrapped.load(std::memory_order_relaxed) && preset::g_ngx_seen.load(std::memory_order_relaxed)) {
        if (selected == preset::g_ngx_preset.load(std::memory_order_relaxed)) {
          char text[256];
          std::snprintf(text, sizeof(text), T(Str::kPresetInUse_u7), kPresets[index]);
          summary = text;
          if (selected != 0) color = ui::Accent;
        } else {
          summary = T(Str::kThisGameCreatesDlssItself_10d5);
          color = ui::Warning;
        }
      } else if (!preset::g_wrapped.load(std::memory_order_relaxed) || status == preset::Status::kNotSeen) {
        summary = T(Str::kWaitingForTheGameS_c616);
      } else if (status == preset::Status::kUnknownAbi) {
        summary = T(Str::kThisGameSDlssOptions_40fe);
        color = ui::Warning;
      } else if (status == preset::Status::kRejected) {
        summary = T(Str::kStreamlineRefusedThePresetThe_7f75);
        color = ui::Warning;
      } else if (status == preset::Status::kApplied) {
        summary = std::string(T(Str::kApplied_4470)) + kPresets[index] + ".";
        color = ui::Accent;
      } else {
        summary = game_preset_text(preset::g_game_preset.load(std::memory_order_relaxed));
      }
      const char* kShort[] = {T(Str::kGame_2327), "J", "K", "L", "M"};
      static_assert(std::size(kShort) == std::size(kPresets));
      ui::SettingOrLocked("##dlss_sr_row", T(Str::kDlssSuperResolutionPreset_fa7d), T(Str::kReplacesTheGameSDlss_c596), locked, [&] {
        if (!ui::Segmented("##dlss_sr_preset", index, kShort, static_cast<int>(std::size(kShort)))) return;
        preset::g_selected.store(kValues[index], std::memory_order_relaxed);
        mfgunlock::drsoverride::g_ngx_presets[0].chosen.store(kValues[index] != 0, std::memory_order_relaxed);
        TryInstallPresetHook();
#if defined(MFGUNLOCK_NATIVE_XEMFG)
        mfgunlock::scenefeed::DlssPresetChanged();  // 1.13.1
#endif
        reshade::set_config_value(nullptr, kConfigSection, "DlssSuperResolutionPreset",
                                  static_cast<int>(kValues[index]));
      });
      if (locked == nullptr) ui::StatusChip(summary.c_str(), color);
    }
    // 1.6 (plan B.6): DLSS Ray Reconstruction preset, applied during play.
    {
      namespace preset = mfgunlock::dlsspreset;
      const char* kPresets[] = {T(Str::kGameDefault_d21e), T(Str::kPresetD_5c5a), T(Str::kPresetE_5ded), T(Str::kPresetFDlss45_6e12)};
      constexpr uint32_t kValues[] = {0, static_cast<uint32_t>(sl::DLSSDPreset::ePresetD),
          static_cast<uint32_t>(sl::DLSSDPreset::ePresetE), static_cast<uint32_t>(sl::DLSSDPreset::ePresetF)};
      const uint32_t selected = preset::g_rr_selected.load(std::memory_order_relaxed);
      int index = 0;
      for (int i = 0; i < static_cast<int>(std::size(kValues)); ++i)
        if (kValues[i] == selected) index = i;
      const auto status = static_cast<preset::Status>(preset::g_rr_status.load(std::memory_order_relaxed));
      const bool wrapped = preset::g_rr_wrapped.load(std::memory_order_relaxed);
      // 1.13.1: not a game with Ray Reconstruction: its Streamline is loaded (or MFG Unlock's own is), and neither
      // the plug-in nor the model is loaded or beside it.
      static bool shipped = false, looked = false;
      if (!wrapped && !looked && GetModuleHandleW(L"sl.interposer.dll") != nullptr) {
        looked = true;
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::error_code error;
        for (const auto& folder : {mfgunlock::sllocation::GameInterposer().parent_path(), std::filesystem::path(exe).parent_path()})
          shipped = shipped || (!folder.empty() && (std::filesystem::exists(folder / L"sl.dlss_d.dll", error) ||
                                                    std::filesystem::exists(folder / L"nvngx_dlssd.dll", error)));
      }
      const bool present = wrapped || shipped || GetModuleHandleW(L"sl.dlss_d.dll") != nullptr ||
                           GetModuleHandleW(L"nvngx_dlssd.dll") != nullptr;
      const char* locked = feed_serves || (looked && !present) ? T(Str::kRrNotUsed_u2) : nullptr;
      std::string summary;
      ImVec4 color = ui::Muted;
      if (!wrapped || status == preset::Status::kNotSeen) {
        summary = T(Str::kWaitingForTheGameS_de5a);
      } else if (mfgunlock::drsoverride::g_ngx_presets[1].AppWins()) {
        summary = T(Str::kNvidiaAppPreset_u1);
        if (selected != 0) color = ui::Warning;
      } else if (status == preset::Status::kUnknownAbi) {
        summary = T(Str::kThisGameSRayReconstruction_889a);
        color = ui::Warning;
      } else if (status == preset::Status::kRejected) {
        summary = T(Str::kStreamlineRefusedThePresetThe_41b6);
        color = ui::Warning;
      } else if (status == preset::Status::kApplied) {
        summary = std::string(T(Str::kApplied_4470)) + kPresets[index] + ".";
        color = ui::Accent;
      } else {
        summary = game_preset_text(preset::g_rr_game_preset.load(std::memory_order_relaxed));
      }
      const char* kShort[] = {T(Str::kGame_2327), "D", "E", "F"};
      static_assert(std::size(kShort) == std::size(kPresets));
      ui::SettingOrLocked("##dlss_rr_row", T(Str::kDlssRayReconstructionPreset_1004), T(Str::kReplacesTheGameSDlss_7099), locked, [&] {
        if (!ui::Segmented("##dlss_rr_preset", index, kShort, static_cast<int>(std::size(kShort)))) return;
        preset::g_rr_selected.store(kValues[index], std::memory_order_relaxed);
        mfgunlock::drsoverride::g_ngx_presets[1].chosen.store(kValues[index] != 0, std::memory_order_relaxed);
        reshade::set_config_value(nullptr, kConfigSection, "DlssRayReconstructionPreset",
                                  static_cast<int>(kValues[index]));
      });
      if (locked == nullptr) ui::StatusChip(summary.c_str(), color);
    }
    // 1.12.2: DLSS Frame Generation preset, answered to the provider's driver profile read
    // (drs_override.hpp). The provider reads it once, when it starts frame generation.
    {
      namespace drs = mfgunlock::drsoverride;
      const uint32_t selected = drs::g_fg_preset.load(std::memory_order_relaxed);
      const uint32_t read = drs::g_fg_preset_read.load(std::memory_order_acquire);
      const uint32_t driver = drs::g_fg_preset_driver.load(std::memory_order_relaxed);
      const uint32_t startup = drs::g_fg_preset_startup.load(std::memory_order_relaxed);
      const auto letter = [](uint32_t preset) { return std::string(1, drs::FgPresetLetter(preset)); };
      // The provider reads the preset once. A session that started with "Game" never hooked the read, so
      // once the provider is loaded the read may already have happened unseen: a change needs a restart.
      const bool provider_loaded =
          mfgunlock::framecount::g_dlssg_version_seen.load(std::memory_order_acquire);
      const bool live = drs::g_ceiling_live.load(std::memory_order_relaxed);
      // 1.13.1: where the live change is never made (addon_live_settings.inl, StepPreset), said before the click.
      const bool never_live = !live || mfgunlock::framecount::g_force_fg_enabled.load(std::memory_order_relaxed) ||
                              mfgunlock::xmx::preada::Admitted() || strcmp(RenderApiName(render_api), "Vulkan") == 0;
      const bool started = read != UINT32_MAX || provider_loaded;
      // 1.13.1: with the live change, only when it could not be made (addon_live_settings.inl).
      const bool restart = selected != startup &&
                           (never_live ? started
                                       : mfgunlock::livesettings::g_preset_needs_restart.load(std::memory_order_acquire));
      // One line: what this session uses, or what a change still waits for.
      std::string summary;
      ImVec4 color = ui::Muted;
      if (selected != 0 && drs::g_install_failed.load(std::memory_order_acquire)) {
        summary = T(Str::kDlssgPresetUnavailable_n116);
        color = ui::Danger;
      } else if (restart) {
        summary = T(Str::kDlssgPresetRestart_n114);
        color = ui::Warning;
      } else if (selected != startup || (read == UINT32_MAX && selected != 0)) {
        summary = T(Str::kDlssgPresetPending_n115);
        color = ui::Warning;
      } else {
        if (read != UINT32_MAX && startup != 0 && read == startup) {
          summary = std::string(T(Str::kDlssgPresetGiven_n113)) + letter(read) + ".";
          color = ui::Accent;
        } else if (read != UINT32_MAX && driver != 0 && driver != UINT32_MAX) {
          summary = std::string(T(Str::kDlssgPresetDriverProfile_n112)) + letter(driver) + ".";
        } else {
          summary = T(Str::kDlssgPresetProvider_n111);
        }
        if (never_live && started) summary += T(Str::kChangeNextLaunch_u4);
      }
      // XMX: Intel's model generates; NVIDIA's preset changes nothing.
      const char* locked = xmx_selected ? T(Str::kFgPresetXmx_u3) : nullptr;
      const char* kShort[] = {T(Str::kGame_2327), "A", "B", "C"};
      int index = selected <= 3 ? static_cast<int>(selected) : 0;
      ui::SettingOrLocked("##dlss_fg_row", T(Str::kDlssgPreset_n109), T(Str::kDlssgPresetDesc_n110), locked, [&] {
        if (!ui::Segmented("##dlss_fg_preset", index, kShort, static_cast<int>(std::size(kShort)))) return;
        drs::g_fg_preset.store(static_cast<uint32_t>(index), std::memory_order_relaxed);
        if (index != 0) drs::TryInstall();  // nvapi64.dll is mapped by now; never loaded from here
        reshade::set_config_value(nullptr, kConfigSection, "DlssFrameGenerationPreset", index);
      });
      if (locked == nullptr) ui::StatusChip(summary.c_str(), color);
    }
    }

    mfgunlock::ui::Section(T(Str::kStreamlineRuntimeSection_n130), T(Str::kStreamlineRuntimeSectionDesc_n131));
    {
    mfgunlock::ui::Card runtime_card("##streamline_runtime_card");
    // 1.12.2: Streamline's runtime selection, moved here from Support > Advanced with what it did.
    // The OTA flags are slInit's (framecount.hpp InitWithPolicy), with the NVIDIA app's Streamline
    // override answered alongside (drs_override.hpp); no file is touched.
    {
      const char* kRuntimeModes[] = {
          T(Str::kGameDefault_d21e), T(Str::kPreferLocalRuntimeDisableOta_b895),
          T(Str::kForceNvidiaOtaRuntime_2fd9)};
      int runtime_mode = static_cast<int>(
          g_configured_runtime_selection_mode.load(std::memory_order_relaxed));
      const int active_mode = static_cast<int>(
          mfgunlock::framecount::g_runtime_selection_mode.load(std::memory_order_relaxed));
      const bool observed =
          mfgunlock::framecount::g_runtime_selection_observed.load(std::memory_order_acquire);
      // The summary describes this session; the restart note, a change for the next one.
      std::string summary;
      if (active_mode == 0) {
        summary = T(Str::kOtaDefault_n118);
      } else if (observed && mfgunlock::framecount::g_runtime_selection_result.load(std::memory_order_relaxed) !=
                                 static_cast<unsigned int>(sl::Result::eOk)) {
        summary = T(Str::kOtaFailed_n121);
      } else if (observed) {
        summary = active_mode == 2 ? T(Str::kOtaAppliedOn_n119) : T(Str::kOtaAppliedOff_n120);
      } else if (GetModuleHandleW(L"sl.dlss_g.dll") != nullptr && !HasEarlyLoadEntry()) {
        // Streamline loaded its plugins without the addon seeing slInit: the Support page's
        // Advanced controls offer early loading.
        summary = std::string(T(Str::kStreamlineInitializedBeforeNormalAddon_f5b9)) + " " +
                  T(Str::kOtaEarlyLoad_n126);
      } else {
        summary = T(Str::kOtaPending_n127);
      }
      // Where the DLSS-G plugin came from, which is what the choice is about. The NVIDIA app's override
      // copy is not named sl.dlss_g.dll (190_E658700.dll in Cyberpunk 2077): the module whose version
      // was observed first, the name only without it.
      HMODULE plugin = mfgunlock::framecount::g_active_streamline_module.load(std::memory_order_acquire);
      if (plugin == nullptr) plugin = GetModuleHandleW(L"sl.dlss_g.dll");
      if (plugin != nullptr) {
        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(plugin, path, MAX_PATH) != 0) {
          std::wstring lower(path);
          for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
          summary += std::string(T(Str::kOtaPluginFrom_n123)) +
                     (lower.find(L"\\nvidia\\ngx\\") != std::wstring::npos ? T(Str::kOtaFromDownloads_n124)
                                                                           : T(Str::kOtaFromGame_n125)) +
                     ".";
        }
      }
      ui::Setting("##runtime_selection_row", T(Str::kStreamlineRuntimeSelection_7ca9),
                  T(Str::kSelectsWhichCompleteStreamlineRuntime_6095), [&] {
        if (ImGui::Combo("##runtime_selection", &runtime_mode, kRuntimeModes,
                         static_cast<int>(std::size(kRuntimeModes)))) {
          g_configured_runtime_selection_mode.store(static_cast<unsigned int>(runtime_mode),
                                                    std::memory_order_relaxed);
          reshade::set_config_value(nullptr, kConfigSection, "RuntimeSelectionMode", runtime_mode);
        }
      });
      if (runtime_mode != active_mode) ui::StatusChip(T(Str::kOtaRestart_n122), ui::Warning);
      else ui::StatusChip(summary.c_str(), active_mode != 0 && observed ? ui::Accent : ui::Muted);
    }
    // 1.12.2: the game started Streamline before the addon loaded (TLOU Part II), so a chosen runtime
    // could not apply: early loading from here, instead of a pointer to the Diagnostics page. Not in the
    // standalone, which has no ReShade.ini and loads its add-on at device creation.
    {
      static int early_state = 0;  // 0 not tried, 1 saved, 2 failed
      // The same case as the summary's "initialized before normal addon loading".
      const bool missed = mfgunlock::framecount::g_runtime_selection_mode.load(std::memory_order_relaxed) != 0 &&
                          !mfgunlock::framecount::g_runtime_selection_observed.load(std::memory_order_acquire) &&
                          GetModuleHandleW(L"sl.dlss_g.dll") != nullptr &&
                          !mfgunlock::standalone::IsCoreModule(reshade::internal::get_reshade_module_handle());
      if (missed && (early_state != 0 || !HasEarlyLoadEntry())) {
        if (early_state == 0) {
          mfgunlock::ui::ButtonRow early(1);
          if (early(T(Str::kEnableEarlyAddonLoading_a017), T(Str::kAddsThisAddonToReshade_09f4))) {
            early_state = EnsureEarlyLoadEntry() ? 1 : 2;
            reshade::log::message(early_state == 1 ? reshade::log::level::info : reshade::log::level::error,
                                  early_state == 1 ? "mfgunlock: added this addon to ADDON.LoadFromDllMain for the Streamline runtime choice; restart required."
                                                   : "mfgunlock: could not update ADDON.LoadFromDllMain; add the addon manually and restart.");
          }
        }
        if (early_state == 1) mfgunlock::ui::Description(T(Str::kSavedRestartTheGame_a1f6));
        else if (early_state == 2) mfgunlock::ui::Description(T(Str::kReshadeIniCouldNotBe_03d9));
      }
    }
    }

    mfgunlock::ui::Section(T(Str::kImageQuality_d36b),T(Str::kChooseAStableQualityProfile_410c));
    mfgunlock::ui::Card quality_card("##dlssg_quality_card");
    // 1.8: these change NVIDIA's generator, which does not run under XMX.
    if (xmx_selected) ui::StatusChip(T(Str::kXmxSelectedSettingsForNvidia_3e26));
    {
    const char* kHdrModes[] = {
        T(Str::kNativeMostGames_943d), T(Str::kForceUiCompositionAdvanced_71b1),
        T(Str::kAutomaticGuardUiHdrCompatibility_bf7f),
        T(Str::kFinalColorFallbackTroubleshooting_765b)};
    int hdr_mode = static_cast<int>(
        mfgunlock::framecount::g_hdr_compatibility_mode.load(
            std::memory_order_relaxed));
    const char* hdr_summary = T(Str::kNativeGameInputsRecommendedFor_cfe0);
    if (hdr_mode == static_cast<int>(
                        mfgunlock::framecount::HdrCompatibilityMode::kUiRecomposition)) {
      hdr_summary = T(Str::kAdvancedUiSeparationRequiresCorrectly_3c92);
    } else if (hdr_mode == static_cast<int>(
                               mfgunlock::framecount::HdrCompatibilityMode::kAutomaticHybrid)) {
      hdr_summary =
          T(Str::kHdrCompatibilityForHogwartsLegacy_1b1e);
    } else if (hdr_mode == static_cast<int>(
                               mfgunlock::framecount::HdrCompatibilityMode::kFinalColorFallback)) {
      hdr_summary = T(Str::kConservativeHdrUiTroubleshootingFallback_566b);
    }
    ui::Setting("##hdr_compatibility_row", T(Str::kFrameGenerationInputs_ac8c), T(Str::kNativePassesTheGameS_4ced), [&] {
    if (ImGui::Combo("##hdr_compatibility", &hdr_mode, kHdrModes,
                     static_cast<int>(std::size(kHdrModes)))) {
      mfgunlock::framecount::g_hdr_compatibility_mode.store(
          static_cast<unsigned int>(hdr_mode), std::memory_order_relaxed);
      mfgunlock::framecount::NotifyQualityModeChanged();
      reshade::set_config_value(nullptr, kConfigSection,
                                "HDRCompatibilityMode", hdr_mode);
    }
    });
    ui::Note(hdr_summary);

    ImGui::BeginDisabled(xmx_selected);
    bool adaptive_quality =
        g_configured_adaptive_quality.load(std::memory_order_relaxed);
    const std::string adaptive_title = std::string(T(Str::kAdaptiveQualitySuite_ddc2)) + " \xc2\xb7 " + T(Str::kRecommended_024c);
    ui::Setting("##adaptive_quality_row", adaptive_title.c_str(), T(Str::kCoordinatesSilhouetteConfidenceMotionDirection_518f), [&] {
    if (mfgunlock::ui::CheckToggle("##adaptive_quality", &adaptive_quality)) {
      g_configured_adaptive_quality.store(adaptive_quality,
                                          std::memory_order_relaxed);
      reshade::set_config_value(nullptr, kConfigSection,
                                "ExperimentalAdaptiveQuality",
                                adaptive_quality ? 1 : 0);
    }
    });
    ui::Note(T(Str::kCoordinatesTheExistingImprovementsFor_9e76));
    if (adaptive_quality !=
        g_adaptive_quality.load(std::memory_order_relaxed))
      ui::StatusChip(T(Str::kSavedForNextLaunchRestart_21d0), ui::Warning);

    if (adaptive_quality) {
      const char* kAdaptiveProfiles[] = {
          T(Str::kStableCompatibility_1945),
          T(Str::kSmoothTransitions_2d5b),
          T(Str::kBalancedRecommended_5b47)};
      int adaptive_profile = static_cast<int>(
          mfgunlock::adaptivequality::NormalizeProfile(
              g_configured_adaptive_quality_profile.load(
                  std::memory_order_relaxed))) - 1;
      const char* profile_summary =
          adaptive_profile == 2
              ? T(Str::kBalancedHandlingOfMovingEdges_556e)
              : adaptive_profile == 1
                    ? T(Str::kSmootherConfidenceTransitionsForFine_6d22)
                    : T(Str::kOriginalCompatibilityProfile_fdd3);
      ui::Setting("##adaptive_quality_profile_row", T(Str::kAdaptiveQualityProfile_eb7b),
                  T(Str::kV3NormalizesLumaChromaDisagreement_1351), [&] {
      if (ImGui::Combo("##adaptive_quality_profile", &adaptive_profile,
                       kAdaptiveProfiles,
                       static_cast<int>(std::size(kAdaptiveProfiles)))) {
        const auto selected = mfgunlock::adaptivequality::NormalizeProfile(
            static_cast<unsigned int>(adaptive_profile + 1));
        g_configured_adaptive_quality_profile.store(
            static_cast<unsigned int>(selected),
            std::memory_order_relaxed);
        reshade::set_config_value(
            nullptr, kConfigSection, "AdaptiveQualityProfile",
            static_cast<int>(selected));
      }
      });
      ui::Note(profile_summary);
      if (g_configured_adaptive_quality_profile.load(
              std::memory_order_relaxed) !=
          g_adaptive_quality_profile.load(std::memory_order_relaxed)) {
        ui::StatusChip(T(Str::kSavedForNextLaunchRestart_21d0), ui::Warning);
      }
    }
    ImGui::EndDisabled();
  }

  if (page == UiPage::Support && mfgunlock::ui::SectionHeader(T(Str::kAdvancedCompatibilityControls_ef87), false)) {
    // 1.12.2: Streamline runtime selection moved to the Quality page.
    int count = static_cast<int>(g_max_count.load(std::memory_order_relaxed));
    SetNextItemWidthWithHelp(T(Str::kReportedMultiframecountmax_553b));
    if (mfgunlock::ui::SliderInt(T(Str::kReportedMultiframecountmax_553b), &count,
                         static_cast<int>(kMinCount),
                         static_cast<int>(kMaxCount))) {
      count = std::clamp(count, static_cast<int>(kMinCount),
                         static_cast<int>(kMaxCount));
      g_max_count.store(static_cast<unsigned int>(count),
                        std::memory_order_relaxed);
      reshade::set_config_value(nullptr, kConfigSection, "MaxCount", count);
    }
    HelpMarker(
        T(Str::kControlsTheMaximumGeneratedFrame_f51d));

    ImGui::BeginDisabled(xmx_selected);
    bool temporal =
        g_configured_temporal_fix.load(std::memory_order_relaxed);
    if (mfgunlock::ui::CheckToggle(T(Str::kTemporalMidpointFix_2a22), &temporal)) {
      g_configured_temporal_fix.store(temporal,
                                      std::memory_order_relaxed);
      reshade::set_config_value(nullptr, kConfigSection, "TemporalFix",
                                temporal ? 1 : 0);
    }
    HelpMarker(
        T(Str::kCorrectsAdaMidpointCompactionAt_3396));

    bool blackwell = g_configured_blackwell_framework_kernels.load(
        std::memory_order_relaxed);
    if (mfgunlock::ui::CheckToggle(T(Str::kPreferValidatedBlackwellFrameworkKernels_e57c),
                        &blackwell)) {
      g_configured_blackwell_framework_kernels.store(
          blackwell, std::memory_order_relaxed);
      reshade::set_config_value(nullptr, kConfigSection,
                                "BlackwellFrameworkKernels",
                                blackwell ? 1 : 0);
    }
    HelpMarker(
        T(Str::kUsesTheFullValidatedMotion_af84));

    ImGui::EndDisabled();
    bool flip_off =
        g_configured_force_flip_meter_off.load(std::memory_order_relaxed);
    if (mfgunlock::ui::CheckToggle(T(Str::kLegacySoftwareFlipPacing_8d9a), &flip_off)) {
      g_configured_force_flip_meter_off.store(flip_off,
                                               std::memory_order_relaxed);
      reshade::set_config_value(nullptr, kConfigSection,
                                "ForceFlipMeteringOff", flip_off ? 1 : 0);
    }
    HelpMarker(
        T(Str::kCompatibilityFallbackForOlderStreamline_2186));

    const int active_runtime_mode = static_cast<int>(
        mfgunlock::framecount::g_runtime_selection_mode.load(
            std::memory_order_relaxed));
    if (active_runtime_mode != static_cast<int>(
                                   mfgunlock::framecount::RuntimeSelectionMode::kGameDefault) &&
        !mfgunlock::framecount::g_runtime_selection_observed.load(
            std::memory_order_acquire) &&
        !HasEarlyLoadEntry()) {
      ImGui::TextColored(kUiWarning,
                         T(Str::kStreamlineInitializedBeforeNormalAddon_f5b9));
      if (ImGui::Button(T(Str::kEnableEarlyAddonLoading_a017))) {
        EnsureEarlyLoadEntry();
      }
      HelpMarker(
          T(Str::kAddsThisAddonSCurrent_9025));
    }

    ImGui::Spacing();
    ImGui::TextDisabled(T(Str::kImageQualityCompatibility_4707));
    ImGui::BeginDisabled(xmx_selected);
    DrawAdvancedQualityControls(
        g_configured_adaptive_quality.load(std::memory_order_relaxed));
    ImGui::EndDisabled();
  }
  }

  if (page == UiPage::Quality) layerviewdrive::DrawSection();  // 1.13.1
