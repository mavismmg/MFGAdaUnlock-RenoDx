// SPDX-License-Identifier: MIT
// 1.12.2 (item 5): which loaded modules are other frame generation mods (fg_conflicts.hpp).
#include <cstdlib>
#include <iostream>

#include "../src/addons/mfgunlock/fg_conflicts.hpp"

#define CHECK(condition)                                                    \
  do {                                                                      \
    if (!(condition)) {                                                     \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition \
                << '\n';                                                    \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

using namespace mfgunlock::fgconflicts;

int main() {
  // Distinctive file names, whatever the resource.
  CHECK(Classify(L"OptiScaler.dll", L"") == Mod::kOptiScaler);
  CHECK(Classify(L"OptiScaler.asi", L"") == Mod::kOptiScaler);
  CHECK(Classify(L"dlssg_to_fsr3_amd_is_better.dll", L"") == Mod::kDlssgToFsr3);
  CHECK(Classify(L"DLSSG-TO-FSR3.dll", L"") == Mod::kDlssgToFsr3);
  CHECK(Classify(L"dlss-enabler-upscaler.dll", L"") == Mod::kDlssEnabler);
  CHECK(Classify(L"Uniscaler.asi", L"") == Mod::kUniscaler);
  // A proxy name: only its resource says what it is.
  CHECK(Classify(L"dxgi.dll", L"") == Mod::kNone);
  CHECK(Classify(L"dxgi.dll", L"Microsoft Windows Operating System DirectX Graphics Infrastructure") == Mod::kNone);
  CHECK(Classify(L"dxgi.dll", L"ReShade ReShade") == Mod::kNone);  // ReShade itself is not one
  CHECK(Classify(L"dxgi.dll", L"OptiScaler OptiScaler") == Mod::kOptiScaler);
  CHECK(Classify(L"winmm.dll", L"DLSS Enabler") == Mod::kDlssEnabler);
  CHECK(Classify(L"nvngx.dll", L"OptiScaler") == Mod::kOptiScaler);
  CHECK(Classify(L"version.dll", L"dlssg-to-fsr3") == Mod::kDlssgToFsr3);
  CHECK(Classify(L"plugin.asi", L"Uniscaler") == Mod::kUniscaler);
  // Not a proxy name: a resource alone is not enough (the game's own DLLs may mention anything).
  CHECK(Classify(L"game.dll", L"OptiScaler") == Mod::kNone);
  CHECK(Classify(L"renodx-mfgunlock.addon64", L"") == Mod::kNone);
  CHECK(Classify(L"sl.interposer.dll", L"NVIDIA Streamline") == Mod::kNone);
  CHECK(IsProxyName(L"dinput8.dll") && IsProxyName(L"x.asi") && !IsProxyName(L"asi") && !IsProxyName(L"d3d12core.dll"));
  CHECK(std::string(Name(Mod::kOptiScaler)) == "OptiScaler" && std::string(Name(Mod::kNone)).empty());
  std::cout << "fg_conflicts: ok\n";
  return 0;
}
