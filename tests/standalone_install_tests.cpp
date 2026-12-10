// SPDX-License-Identifier: MIT
// 1.12.2 (item 4, stage 3): the standalone's file name changes (standalone_install.hpp), on a temporary folder.
#include <windows.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

#include "../src/addons/mfgunlock/standalone_install.hpp"

#define CHECK(condition)                                                    \
  do {                                                                      \
    if (!(condition)) {                                                     \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition \
                << '\n';                                                    \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

using namespace mfgunlock::standalone;
namespace fs = std::filesystem;

namespace {
void Write(const fs::path& file, const std::string& text) {
  std::ofstream out(file, std::ios::binary);
  out << "MZ padding " << text << " padding";
}
std::string ReadAll(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
}  // namespace

int main() {
  wchar_t temp[MAX_PATH];
  GetTempPathW(MAX_PATH, temp);
  const fs::path root = fs::path(temp) / (L"mfgunlock_standalone_test_" + std::to_wstring(GetCurrentProcessId()));
  const fs::path game = root / L"bin" / L"x64";
  fs::create_directories(game);

  const fs::path self = game / L"dxgi.dll";
  Write(self, std::string("standalone ") + kMarker);
  Write(game / L"version.dll", "a mod ReShadeVersion");  // ReShade under another name
  Write(game / L"d3d12.dll", "some other mod");

  // Who holds each name.
  Status status = Read(self);
  CHECK(status.phase == Phase::kInstalled);
  CHECK(status.current == 0);
  CHECK(status.owners[0] == Owner::kThis);
  CHECK(status.owners[1] == Owner::kOther);
  CHECK(status.owners[2] == Owner::kFree);
  CHECK(status.owners[3] == Owner::kFree);
  CHECK(status.owners[4] == Owner::kReShade);
  CHECK(status.anticheat.empty());
  CHECK(NameIndex(game / L"WINMM.DLL") == 3);
  CHECK(NameIndex(game / L"opengl32.dll") == -1);

  // Another mod's file is never taken, and stays as it was.
  CHECK(Move(self, 4) == Result::kTaken);
  CHECK(Move(self, 1) == Result::kTaken);
  CHECK(ReadAll(game / L"version.dll").find("ReShadeVersion") != std::string::npos);
  CHECK(Exists(self));

  // Move to winmm.dll: a copy there, the current file set aside.
  CHECK(Move(self, 3) == Result::kOk);
  CHECK(!Exists(self));
  CHECK(IsStandalone(game / L"winmm.dll"));
  CHECK(IsStandalone(WithSuffix(self, kOldSuffix)));
  CHECK(!Exists(WithSuffix(game / L"winmm.dll", kTempSuffix)));
  status = Read(self);
  CHECK(status.phase == Phase::kMoving);
  CHECK(status.next == 3);

  // Undo puts it back.
  CHECK(UndoMove(self, 3) == Result::kOk);
  CHECK(Exists(self));
  CHECK(!Exists(game / L"winmm.dll"));
  CHECK(!Exists(WithSuffix(self, kOldSuffix)));
  CHECK(Read(self).phase == Phase::kInstalled);

  // Uninstall and its undo.
  CHECK(Uninstall(self) == Result::kOk);
  CHECK(!Exists(self));
  CHECK(Read(self).phase == Phase::kRemoving);
  CHECK(UndoUninstall(self) == Result::kOk);
  CHECK(Exists(self));
  CHECK(Read(self).phase == Phase::kInstalled);

  // The next start, from winmm.dll, deletes the file set aside; a foreign *.mfgunlock-old stays.
  CHECK(Move(self, 3) == Result::kOk);
  Write(game / L"other.dll.mfgunlock-old", "not ours");
  CHECK(CleanupOld(game) == 1);
  CHECK(!Exists(WithSuffix(self, kOldSuffix)));
  CHECK(Exists(game / L"other.dll.mfgunlock-old"));
  CHECK(Read(game / L"winmm.dll").current == 3);
  CHECK(Read(game / L"winmm.dll").owners[0] == Owner::kFree);

  // A leftover of our own in the way is cleared; a foreign one stops the move.
  Write(WithSuffix(game / L"winmm.dll", kOldSuffix), "foreign");
  CHECK(Move(game / L"winmm.dll", 0) == Result::kFailed);
  CHECK(Exists(game / L"winmm.dll"));
  CHECK(!Exists(game / L"dxgi.dll"));
  DeleteFileW(WithSuffix(game / L"winmm.dll", kOldSuffix).c_str());
  CHECK(Move(game / L"winmm.dll", 0) == Result::kOk);

  // An anti-cheat beside the game, or two folders above it.
  fs::create_directories(root / L"EasyAntiCheat");
  CHECK(DetectAntiCheat(game) == "Easy Anti-Cheat");

  std::error_code ec;
  fs::remove_all(root, ec);
  std::cout << "standalone_install_tests passed\n";
  return 0;
}
