// SPDX-License-Identifier: MIT
#include <cstdlib>
#include <fstream>
#include <iostream>

#include "../src/addons/mfgunlock/start_guard.hpp"
#include "../src/addons/mfgunlock/support_files.hpp"
#include "../src/addons/mfgunlock/system_info.hpp"

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                         \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition     \
                << '\n';                                                        \
      std::abort();                                                              \
    }                                                                           \
  } while (false)

using namespace mfgunlock::support;
namespace fs = std::filesystem;

int main() {
  {
    using namespace mfgunlock::system;
    constexpr int kRgba8 = 28;
    CHECK(std::string(OutputName(kFormatRgb10a2, true)) == "HDR10");
    CHECK(std::string(OutputName(kFormatRgb10a2, false)) == "SDR (10-bit)");
    CHECK(std::string(OutputName(kRgba8, true)) == "SDR");   // SDR game on an HDR desktop
    CHECK(std::string(OutputName(kFormatRgba16Float, true)) == "scRGB");
    CHECK(OutputIsScrgb(kFormatRgba16Float) && !OutputIsScrgb(kFormatRgb10a2));
    CHECK(DriverName(0x10DE, 32, 0, 16, 2101) == "621.01");
    CHECK(DriverName(0x10DE, 32, 0, 15, 9505) == "595.05");
    CHECK(DriverName(0x1002, 32, 0, 21, 1000) == "32.0.21.1000");
    CHECK(WindowsName(10, 26300) == "11 (26300)" && WindowsName(10, 19045) == "10 (19045)");
    CHECK(!ReadMachine().windows.empty());
    // 1.10.0: HAGS from the registry value, and the names the report uses.
    CHECK(HagsFromMode(true, 2) == Hags::kOn && HagsFromMode(true, 1) == Hags::kOff);
    CHECK(HagsFromMode(false, 2) == Hags::kUnknown && HagsFromMode(true, 7) == Hags::kUnknown);
    CHECK(std::string(HagsName(Hags::kOn)) == "on" && std::string(HagsName(Hags::kOff)) == "off");
    CHECK(std::string(HagsName(Hags::kUnknown)).find("not set") != std::string::npos);
    const Hags here = ReadHags();  // any answer; it must not fail on this PC
    CHECK(here == Hags::kOn || here == Hags::kOff || here == Hags::kUnknown);
    CHECK(NgxCoreVersion().empty());  // the test process maps no NGX core
  }

  CHECK(ShouldApplyPanelFont(false, false, true));
  CHECK(!ShouldApplyPanelFont(true, false, true));   // cleared by the player later
  CHECK(!ShouldApplyPanelFont(false, true, true));   // the player's own font
  CHECK(!ShouldApplyPanelFont(false, false, false)); // not on this Windows

  wchar_t temp[MAX_PATH]{};
  GetTempPathW(MAX_PATH, temp);
  const fs::path folder = fs::path(temp) / (L"mfg-support-test-" + std::to_wstring(GetCurrentProcessId()));
  fs::remove_all(folder);
  fs::create_directories(folder);
  const auto marker = folder / kMarkerName;

  // A first run and a clean exit leave nothing to report.
  BeginSession(folder);
  CHECK(fs::exists(marker) && !g_previous_unclean.load());
  EndSession(folder);
  CHECK(!fs::exists(marker));
  BeginSession(folder);
  CHECK(!g_previous_unclean.load());

  // Another live process owns the marker: not a crash, and it is not ours to delete.
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  wchar_t command[] = L"cmd.exe /c exit 0";
  CHECK(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child));
  { std::ofstream(marker, std::ios::trunc) << child.dwProcessId; }
  BeginSession(folder);
  CHECK(!g_previous_unclean.load());
  { std::ofstream(marker, std::ios::trunc) << child.dwProcessId; }
  EndSession(folder);
  CHECK(fs::exists(marker));
  // The same process gone with its marker left behind: an unclean end.
  ResumeThread(child.hThread);
  WaitForSingleObject(child.hProcess, 10000);
  CloseHandle(child.hThread);
  CloseHandle(child.hProcess);
  BeginSession(folder);
  CHECK(g_previous_unclean.exchange(false));
  EndSession(folder);

  // An empty or damaged marker still means the last session did not finish.
  { std::ofstream(marker, std::ios::trunc) << "x"; }
  BeginSession(folder);
  CHECK(g_previous_unclean.exchange(false));
  EndSession(folder);

  // 1.8.3: unclean exits in a row are counted; ReShade's startup copies of the
  // addon in the same process neither count nor end the session.
  constexpr DWORD kGone = 0xFFFFFFF0;  // no such process
  CHECK(!fs::exists(marker));
  BeginSession(folder, kGone);
  CHECK(g_unclean_streak.load() == 0);
  for (uint32_t crash = 1; crash <= kSafeModeOffer; ++crash) {
    BeginSession(folder);  // the previous process died with its marker
    CHECK(g_previous_unclean.exchange(false) && g_unclean_streak.load() == crash);
    BeginSession(folder);  // a second copy of the addon in this process
    CHECK(!g_previous_unclean.load() && g_unclean_streak.load() == crash);
    { std::ofstream(marker, std::ios::trunc) << kGone << ' ' << crash; }
  }
  BeginSession(folder);
  CHECK(g_unclean_streak.load() == kSafeModeOffer + 1);
  ResetStreak(folder);  // "Dismiss"
  CHECK(g_unclean_streak.load() == 0 && ReadStreak(marker) == 0);
  EndSession(folder);  // a clean exit
  BeginSession(folder, kGone);
  CHECK(g_unclean_streak.load() == 0);
  { std::ofstream(marker, std::ios::trunc) << kGone; }  // a 1.8.2 marker: pid only
  BeginSession(folder);
  CHECK(g_previous_unclean.exchange(false) && g_unclean_streak.load() == 1);
  EndSession(folder);

  // 1.11.0 (S1): the decision, and a session that reached closing before TerminateProcess.
  CHECK(!EndedUnclean(true, false, Stage::kRunning, true));    // this process
  CHECK(!EndedUnclean(false, true, Stage::kRunning, false));   // another live copy of the game
  CHECK(EndedUnclean(false, false, Stage::kRunning, false));    // gone while running: a crash
  CHECK(!EndedUnclean(false, false, Stage::kClosing, false));  // gone while closing: a normal exit
  CHECK(EndedUnclean(false, false, Stage::kClosing, true));     // the crash record says otherwise
  BeginSession(folder, kGone);
  MarkStage(folder, Stage::kClosing, kGone);
  CHECK(ReadFullMarker(marker).stage == Stage::kClosing && ReadFullMarker(marker).start != 0);
  BeginSession(folder);  // kGone ended without EndSession, but while closing
  CHECK(!g_previous_unclean.load() && g_unclean_streak.load() == 0);
  MarkStage(folder, Stage::kClosing, kGone);  // not its marker any more
  CHECK(ReadFullMarker(marker).stage == Stage::kRunning);
  MarkStage(folder, Stage::kClosing);
  MarkStage(folder, Stage::kRunning);  // a new swap chain after a fullscreen switch
  CHECK(ReadFullMarker(marker).stage == Stage::kRunning);
  { std::ofstream(marker, std::ios::trunc) << kGone << " 2 1 1"; }  // closing, started at FILETIME 1
  { std::ofstream(folder / L"MFGAdaUnlock-crash.txt") << "crash"; }   // written after it
  BeginSession(folder);
  CHECK(g_previous_unclean.exchange(false) && g_unclean_streak.load() == 3);
  fs::remove(folder / L"MFGAdaUnlock-crash.txt");
  EndSession(folder);

  // Safe mode: requested once, held by every copy in the next process, gone after it.
  CHECK(!ConsumeSafeMode(folder) && !g_safe_mode.load());
  CHECK(RequestSafeMode(folder));
  CHECK(ConsumeSafeMode(folder) && g_safe_mode.load());
  CHECK(ConsumeSafeMode(folder));  // ReShade's next copy of the addon
  CHECK(!ConsumeSafeMode(folder, kGone) && !fs::exists(folder / kSafeModeName));
  CHECK(!g_safe_mode.load());

  CHECK(IsSupportFile(L"ReShade.log") && IsSupportFile(L"reshade.log1") && IsSupportFile(L"MFGAdaUnlock-XeMFG.log"));
  CHECK(IsSupportFile(L"MFGAdaUnlock.ini"));
  CHECK(IsSupportFile(L"MFGUnlock-Core.log") && IsSupportFile(L"MFGUnlock-Core.log.prev") && IsSupportFile(L"MFGUnlock-Core-crash.log") && !IsSupportFile(L"MFGUnlock-Core.ini"));
  CHECK(IsSupportFile(L"sl.log") && IsSupportFile(L"SL.LOG") && !IsSupportFile(L"sl.interposer.dll"));
  CHECK(!IsSupportFile(L"ReShade.ini") && !IsSupportFile(L"game.log") && !IsSupportFile(L"save.dat"));

  // A log the game still holds open for writing is copied too.
  const auto held = folder / L"ReShade.log";
  const HANDLE writer = CreateFileW(held.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  CHECK(writer != INVALID_HANDLE_VALUE);
  DWORD written = 0;
  CHECK(WriteFile(writer, "log text", 8, &written, nullptr));
  { std::ofstream(folder / L"MFGAdaUnlock.ini") << "[DLSSG]\n"; }
  { std::ofstream(folder / L"save.dat") << "private"; }
  // Too large to attach: skipped, the rest still saved.
  { std::ofstream big(folder / L"ReShade.log1", std::ios::binary); big.seekp(std::streamoff(kMaxCopiedFile + 1)); big.put('x'); }
  const auto saved = Save(folder, "report text", L"stamp");
  CHECK(saved.ok && saved.copied == 2);
  CloseHandle(writer);
  CHECK(fs::file_size(saved.folder / L"ReShade.log") == 8);
  CHECK(fs::exists(saved.folder / L"MFGAdaUnlock.ini") && fs::exists(saved.folder / L"report.txt"));
  CHECK(!fs::exists(saved.folder / L"save.dat") && !fs::exists(saved.folder / L"ReShade.log1"));

  // 32-bit games: from the helper's folder, the logs of the game's side too, and nothing else of the game's.
  {
    const auto helper = folder / L"MFGUnlock-Helper64";
    fs::create_directories(helper);
    for (const wchar_t* name : {L"MFGUnlock32.log", L"Game_d3d9.log", L"settings.cfg"}) std::ofstream(folder / name) << "x";
    { std::ofstream(helper / L"MFGUnlock-Core.log") << "x"; }
    const auto both = Save(helper, "report text", L"stamp32");
    CHECK(both.ok && both.copied == 3 && fs::exists(both.folder / L"MFGUnlock32.log") && fs::exists(both.folder / L"Game_d3d9.log"));
    CHECK(!fs::exists(both.folder / L"settings.cfg") && !fs::exists(both.folder / L"save.dat"));
  }

  // 2.0.0: the start before this one stopped with the generator on: this one leaves it out, once.
  {
    namespace guard = mfgunlock::startguard;
    const auto starting = folder / guard::kName;
    { std::ofstream(starting) << 0xFFFFFFF0u; }  // no such process
    CHECK(guard::LeaveOut(folder) && guard::LeftOut() && !fs::exists(starting));
    CHECK(guard::LeaveOut(folder));  // the same answer for the whole start
    guard::OnPresent();              // before anything was armed: not counted
    guard::Arm();
    CHECK(fs::exists(starting));
    for (uint32_t i = 1; i < guard::kDrawing; ++i) guard::OnPresent();
    CHECK(fs::exists(starting));
    guard::OnPresent();
    CHECK(!fs::exists(starting));
    guard::Arm();  // a later swap chain of a game that already draws
    CHECK(!fs::exists(starting));
  }

  fs::remove_all(folder);
  std::cout << "PASS: support files\n";
  return 0;
}
