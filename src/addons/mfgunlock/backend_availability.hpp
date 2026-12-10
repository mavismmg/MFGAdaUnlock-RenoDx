// SPDX-License-Identifier: MIT
#pragma once
// 1.12.2 (item 3, first step): which frame generation methods have their files, for the method selector.
// The panel already saves the choice and asks for a restart; this says beforehand when the chosen method
// cannot start for lack of a file, instead of the player finding out after restarting. Read-only: a file
// being there does not promise that the method runs (each backend keeps its own checks at startup).
//
// Decide() is pure (tests/backend_availability_tests.cpp); Probe() reads the disk.
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace mfgunlock::backendfiles {

// libxess_fg.dll 1.3.1.78, the one XMX supports (xmx_generator.hpp).
inline constexpr DWORD kXmxFgTimestamp = 0x69CB0F4D;

enum class Method { kDlssG = 0, kXeMfg = 1, kXmx = 2 };
enum class Availability { kReady, kMissingFg, kMissingXell, kMissingBoth, kWrongFgVersion };

struct Files {
  bool fg = false;           // libxess_fg.dll beside the exe (or OptiScaler\ for XeMFG)
  bool xell = false;         // libxell.dll, likewise
  bool fg_xmx_version = false;  // libxess_fg.dll beside the exe is 1.3.1.78
  bool xmx_fg = false;       // libxess_fg.dll beside the exe itself (XMX does not look in OptiScaler\)
  bool xmx_xell = false;
};

constexpr Availability Decide(Method method, const Files& f) {
  switch (method) {
    case Method::kDlssG:
      return Availability::kReady;  // NVIDIA's own files: the driver and the game's or MFG Unlock's Streamline
    case Method::kXeMfg:
      if (!f.fg && !f.xell) return Availability::kMissingBoth;
      if (!f.fg) return Availability::kMissingFg;
      if (!f.xell) return Availability::kMissingXell;
      return Availability::kReady;
    case Method::kXmx:
      if (!f.xmx_fg && !f.xmx_xell) return Availability::kMissingBoth;
      if (!f.xmx_fg) return Availability::kMissingFg;
      if (!f.fg_xmx_version) return Availability::kWrongFgVersion;
      if (!f.xmx_xell) return Availability::kMissingXell;
      return Availability::kReady;
  }
  return Availability::kReady;
}

inline DWORD PeTimestamp(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  IMAGE_DOS_HEADER dos{};
  IMAGE_NT_HEADERS nt{};
  if (!file.read(reinterpret_cast<char*>(&dos), sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
      !file.seekg(dos.e_lfanew) || !file.read(reinterpret_cast<char*>(&nt), sizeof(nt)))
    return 0;
  return nt.FileHeader.TimeDateStamp;
}

// dir: the running exe's folder (backend::Directory()), where both Intel backends load from.
inline Files Probe(const std::filesystem::path& dir) {
  Files f;
  if (dir.empty()) return f;
  std::error_code ec;
  const auto is = [&](const std::filesystem::path& p) { return std::filesystem::is_regular_file(p, ec); };
  f.xmx_fg = is(dir / L"libxess_fg.dll");
  f.xmx_xell = is(dir / L"libxell.dll");
  f.fg = f.xmx_fg || is(dir / L"OptiScaler" / L"libxess_fg.dll");
  f.xell = f.xmx_xell || is(dir / L"OptiScaler" / L"libxell.dll");
  f.fg_xmx_version = f.xmx_fg && PeTimestamp(dir / L"libxess_fg.dll") == kXmxFgTimestamp;
  return f;
}

}  // namespace mfgunlock::backendfiles
