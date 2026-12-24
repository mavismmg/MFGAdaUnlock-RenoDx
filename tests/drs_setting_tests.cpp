// SPDX-License-Identifier: MIT
// 1.12.2 (item 1): which driver profile reads the addon answers, and the
// NVDRS_SETTING_V1 it gives back (drs_setting.hpp).
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include "../src/addons/mfgunlock/drs_setting.hpp"

#define CHECK(condition)                                                    \
  do {                                                                      \
    if (!(condition)) {                                                     \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition \
                << '\n';                                                    \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

using namespace mfgunlock::drsoverride;

namespace {
uint32_t Dword(const std::vector<uint8_t>& bytes, size_t offset) {
  uint32_t value = 0;
  std::memcpy(&value, bytes.data() + offset, sizeof(value));
  return value;
}
void PutDword(std::vector<uint8_t>& bytes, size_t offset, uint32_t value) {
  std::memcpy(bytes.data() + offset, &value, sizeof(value));
}
}  // namespace

int main() {
  // Nothing chosen: every read passes through, the ceiling's as before 1.12.2.
  for (uint32_t id : {kDynamicMaxFrameCount, kFgPresetSelection, kDlssgMode, kDlssgMultiFrameCount})
    for (int result : {kNvapiOk, kNvapiSettingNotFound, -1}) CHECK(!Decide(id, result, 0, 0).answer);

  // The Dynamic MFG ceiling (1.8.5): answered whatever GetSetting returned; 4x = 3 generated frames.
  for (int result : {kNvapiOk, kNvapiSettingNotFound, -1}) {
    const Answer a = Decide(kDynamicMaxFrameCount, result, 4, 0);
    CHECK(a.answer && a.value == 3);
  }
  CHECK(!Decide(kDynamicMaxFrameCount, kNvapiOk, 7, 0).answer);  // not selectable
  CHECK(!Decide(kDynamicMaxFrameCount, kNvapiOk, 0, 2).answer);  // the preset does not touch the ceiling

  // 2.0.0, the live ceiling: Auto answers too, with the driver's value or 5 (no limit); a failed read stays.
  CHECK(Decide(kDynamicMaxFrameCount, kNvapiSettingNotFound, 0, 0, 0, true, 0).value == 5);
  CHECK(Decide(kDynamicMaxFrameCount, kNvapiOk, 0, 0, 0, true, 2).value == 2);
  CHECK(Decide(kDynamicMaxFrameCount, kNvapiSettingNotFound, 0, 0, 0, true, 2).value == 2);  // the global profile's
  CHECK(Decide(kDynamicMaxFrameCount, kNvapiOk, 0, 0, 0, true, 0).value == 5);
  CHECK(Decide(kDynamicMaxFrameCount, kNvapiOk, 4, 0, 0, true, 2).value == 3);
  CHECK(!Decide(kDynamicMaxFrameCount, -1, 0, 0, 0, true, 2).answer);
  CHECK(!Decide(kFgPresetSelection, kNvapiOk, 0, 0, 0, true, 2).answer);
  CHECK(CeilingValue(0, 9) == 5 && CeilingValue(6, 2) == 5 && CeilingValue(2, 0) == 1);

  // The frame generation preset: only its own setting, only over OK or SETTING_NOT_FOUND.
  for (uint32_t preset = 1; preset <= 3; ++preset) {
    const Answer ok = Decide(kFgPresetSelection, kNvapiOk, 0, preset);
    CHECK(ok.answer && ok.value == preset);
    const Answer missing = Decide(kFgPresetSelection, kNvapiSettingNotFound, 0, preset);
    CHECK(missing.answer && missing.value == preset);
    CHECK(!Decide(kFgPresetSelection, -1, 0, preset).answer);       // a failed read stays the caller's
    CHECK(!Decide(kDlssgMode, kNvapiOk, 0, preset).answer);         // other settings untouched
    CHECK(!Decide(kDynamicMaxFrameCount, kNvapiOk, 0, preset).answer);
  }
  CHECK(!Decide(kFgPresetSelection, kNvapiOk, 0, 4).answer);  // not selectable
  CHECK(IsSelectableFgPreset(0) && IsSelectableFgPreset(3) && !IsSelectableFgPreset(4));
  CHECK(FgPresetLetter(1) == 'A' && FgPresetLetter(3) == 'C' && FgPresetLetter(0) == '?');

  // The Streamline override (runtime selection): Force OTA answers 1, Prefer local 0, Game default nothing.
  for (int result : {kNvapiOk, kNvapiSettingNotFound}) {
    const Answer on = Decide(kSlDlssOverride, result, 0, 0, 1);
    CHECK(on.answer && on.value == 1);
    const Answer off = Decide(kSlDlssOverride, result, 0, 0, 2);
    CHECK(off.answer && off.value == 0);
    CHECK(!Decide(kSlDlssOverride, result, 0, 0, 0).answer);
    CHECK(!Decide(kSlDlssOverride, result, 0, 0, 3).answer);
  }
  CHECK(!Decide(kSlDlssOverride, -1, 0, 0, 1).answer);
  CHECK(!Decide(kFgPresetSelection, kNvapiOk, 0, 0, 1).answer);  // the override touches only its own key
  CHECK(!Decide(kDynamicMaxFrameCount, kNvapiOk, 0, 0, 1).answer);

  // Watched reads: the four DLSS-G settings of 1.8.5, the preset and the Streamline override; nothing else.
  CHECK(IsWatched(kFgPresetSelection) && IsWatched(kDynamicMaxFrameCount) && IsWatched(kDlssgTargetFrameRate));
  CHECK(IsWatched(kSlDlssOverride));
  CHECK(IsWatched(kSrPresetSelection) && IsWatched(kRrPresetSelection) && !IsWatched(0x10E41E03));  // not the FG override enable
  // 2.0.0: the NVIDIA app's Super Resolution or Ray Reconstruction preset gives way only to one chosen in the panel.
  CHECK(DecideNgxPreset(kNvapiOk, 0xFFFFFF, true).answer && DecideNgxPreset(kNvapiOk, 0xFFFFFF, true).value == 0);
  CHECK(!DecideNgxPreset(kNvapiOk, 0xFFFFFF, false).answer);
  CHECK(!DecideNgxPreset(kNvapiOk, 0, true).answer && !DecideNgxPreset(kNvapiSettingNotFound, 11, true).answer);
  CHECK(!Decide(kSrPresetSelection, kNvapiOk, 4, 1, 1, true, 11).answer);

  // The rewrite: over a setting the profile has, its location stays.
  {
    std::vector<uint8_t> bytes(kSettingSize, 0xcd);
    PutDword(bytes, 0, kSettingVersion1);
    PutDword(bytes, kSettingLocationOffset, 2);  // e.g. the base profile
    CHECK(AnswerDword(bytes.data(), kFgPresetSelection, kNvapiOk, 2) == kNvapiOk);
    CHECK(Dword(bytes, 0) == kSettingVersion1);
    CHECK(Dword(bytes, kSettingIdOffset) == kFgPresetSelection);
    CHECK(Dword(bytes, kSettingTypeOffset) == 0);           // NVDRS_DWORD_TYPE
    CHECK(Dword(bytes, kSettingLocationOffset) == 2);
    CHECK(Dword(bytes, kIsCurrentPredefinedOffset) == 0);
    CHECK(Dword(bytes, kCurrentValueOffset) == 2);
    CHECK(bytes[kCurrentValueOffset + 4] == 0xcd);          // nothing past the DWORD
  }
  // Over a missing setting: the current profile, and NVAPI_OK for the caller.
  {
    std::vector<uint8_t> bytes(kSettingSize, 0);
    PutDword(bytes, 0, kSettingVersion1);
    PutDword(bytes, kSettingLocationOffset, 3);
    CHECK(AnswerDword(bytes.data(), kFgPresetSelection, kNvapiSettingNotFound, 1) == kNvapiOk);
    CHECK(Dword(bytes, kSettingLocationOffset) == 0);       // NVDRS_CURRENT_PROFILE_LOCATION
    CHECK(Dword(bytes, kCurrentValueOffset) == 1);
  }
  // 2.1.0: the NVIDIA app's Dynamic mode, with the two games of the same report (target 114 FPS).
  CHECK(AppDynamicHolds(4, 114, 70.0));    // Resident Evil 4: 2x would be 140
  CHECK(!AppDynamicHolds(4, 114, 38.0));   // The Witcher 3: 3x is 114
  CHECK(!AppDynamicHolds(4, 114, 0.0) && !AppDynamicHolds(4, 0, 70.0) && !AppDynamicHolds(0, 114, 70.0));
  std::cout << "drs_setting: ok\n";
  return 0;
}
