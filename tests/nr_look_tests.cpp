// SPDX-License-Identifier: MIT
// 1.12.2 (item 2): DLSS 5's per-pass looks (nr_look.hpp): which look each pass gets, that a change to a
// later pass is a change of the look (the features are recreated), and what each pass's block carries.
#include <windows.h>

#include <cmath>
#include <cstdlib>
#include <iostream>

#include "../src/addons/mfgunlock/nr_look.hpp"

#define CHECK(condition)                                                    \
  do {                                                                      \
    if (!(condition)) {                                                     \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition \
                << '\n';                                                    \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

using namespace mfgunlock::nr;

namespace {
float Float(const Parameters& p, const char* name) {
  float v = -1.f;
  CHECK(p.Get(name, &v) == NVSDK_NGX_Result_Success);
  return v;
}
unsigned Unsigned(const Parameters& p, const char* name) {
  unsigned v = 12345;
  CHECK(p.Get(name, &v) == NVSDK_NGX_Result_Success);
  return v;
}
bool Near(float a, float b) { return std::fabs(a - b) < 1e-6f; }
}  // namespace

int main() {
  // Defaults: every pass is NR as it is, and a default look equals one built field by field.
  Look look;
  for (int i = 0; i < 3; ++i) CHECK(look.Pass(i) == PassLook{});
  CHECK(look == Look{});

  // Pass 1 comes from the base fields; passes 2 and 3 from later[].
  look.preset = 1;
  look.style = 2;
  look.intensity = 150;
  look.tone = 120;
  look.structure = 90;
  look.skin = 80;
  const PassLook first = look.Pass(0);
  CHECK(first.preset == 1 && first.style == 2 && first.intensity == 150 && first.tone == 120 &&
        first.structure == 90 && first.skin == 80);
  CHECK(look.Pass(-1) == first);  // out of range low: pass 1
  look.later[0] = PassLook{0, 1, 60, 70, 100, 100};
  look.later[1] = PassLook{1, 0, 40, 50, 100, 100};
  CHECK(look.Pass(1) == look.later[0]);
  CHECK(look.Pass(2) == look.later[1]);
  CHECK(look.Pass(5) == look.later[1]);  // out of range high: the last later pass

  // A later pass's change is a change of the look: the runtime recreates the features on it.
  Look other = look;
  CHECK(other == look);
  other.later[0].intensity = 61;
  CHECK(!(other == look));
  other = look;
  other.later[1].preset = 0;
  CHECK(!(other == look));

  // What a pass's block carries at creation: its own look, the shared mask and depth convention.
  Parameters p1, p2;
  SetCreation(p1, 1280, 720, look.Pass(0), true, true);
  SetCreation(p2, 1280, 720, look.Pass(1), true, true);
  CHECK(Unsigned(p1, "DLSSNR.Hint.Render.Preset") == 1 && Unsigned(p2, "DLSSNR.Hint.Render.Preset") == 0);
  CHECK(Unsigned(p1, "DLSSNR.Style") == 2 && Unsigned(p2, "DLSSNR.Style") == 1);
  CHECK(Near(Float(p1, "DLSSNR.Intensity"), 1.5f) && Near(Float(p2, "DLSSNR.Intensity"), 0.6f));
  CHECK(Near(Float(p1, "DLSSNR.LocalToneStrength"), 1.2f) && Near(Float(p2, "DLSSNR.LocalToneStrength"), 0.7f));
  CHECK(Near(Float(p1, "DLSSNR.LocalStructureStrength"), 0.9f));
  CHECK(Near(Float(p1, "DLSSNR.SkinStructureStrength"), 0.8f));
  for (const Parameters* p : {&p1, &p2}) {
    CHECK(Unsigned(*p, "DLSSNR.Width") == 1280 && Unsigned(*p, "DLSSNR.Height") == 720);
    CHECK(Unsigned(*p, "DLSSNR.UseAutoMask") == 1 && Unsigned(*p, "DLSSNR.UICorrection") == 0);
    CHECK(Unsigned(*p, "DLSSNR.DepthInverted") == 1 && Unsigned(*p, "DLSSNR.Enabled") == 1);
  }

  CHECK(Describe(look.Pass(1)) == "preset 0, style 1, intensity 60%, tone 70%, structure 100%, skin 100%");
  std::cout << "nr_look: ok\n";
  return 0;
}
