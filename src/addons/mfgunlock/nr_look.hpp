// SPDX-License-Identifier: MIT
#pragma once
// 1.12.2 (item 2): the look of DLSS 5's NR passes, and the values NR reads when a pass's feature is created.
// Shared by nr_runtime.hpp (D3D12) and nr_vulkan.hpp; no D3D12 device or ReShade here, so
// tests/nr_look_tests.cpp can run it.
#include <string>

#include "nr_parameters.hpp"

namespace mfgunlock::nr {

// 1.12.2 (item 2): the look of one NR pass. Each pass is a feature of its own, created and evaluated
// with a parameter block of its own, so a later pass can run another model or a lighter strength.
struct PassLook {
  unsigned preset = 0, style = 0;
  int intensity = 100, tone = 100, structure = 100, skin = 100;  // percent
  bool operator==(const PassLook&) const = default;
};

// The look, read at feature creation; a change recreates the features.
struct Look {
  unsigned preset = 0, style = 0;
  int intensity = 100, tone = 100, structure = 100, skin = 100;  // percent
  bool automask = true;
  // Passes 2 and 3; addon_dlss5.inl puts pass 1's values here while a pass follows pass 1.
  PassLook later[2]{};
  bool operator==(const Look&) const = default;
  // Pass i's look (0 = pass 1).
  PassLook Pass(int i) const {
    if (i <= 0) return PassLook{preset, style, intensity, tone, structure, skin};
    return later[i >= 2 ? 1 : 0];
  }
};

// The values NR reads when a pass's feature is created (D3D12 and Vulkan).
inline void SetCreation(Parameters& p, uint32_t width, uint32_t height, const PassLook& look, bool automask,
                        bool depth_inverted) {
  p.Set("DLSSNR.Enabled", 1);
  p.Set("DLSSNR.Width", width);
  p.Set("DLSSNR.Height", height);
  p.Set("CreationNodeMask", 1u);
  p.Set("VisibilityNodeMask", 1u);
  p.Set("DLSSNR.Hint.Render.Preset", look.preset);
  p.Set("DLSSNR.Style", look.style);
  p.Set("DLSSNR.Intensity", look.intensity / 100.f);
  p.Set("DLSSNR.LocalToneStrength", look.tone / 100.f);
  p.Set("DLSSNR.LocalStructureStrength", look.structure / 100.f);
  p.Set("DLSSNR.SkinStructureStrength", look.skin / 100.f);
  p.Set("DLSSNR.UseAutoMask", automask ? 1u : 0u);
  p.Set("DLSSNR.UICorrection", 0u);
  p.Set("DLSSNR.DepthInverted", depth_inverted ? 1 : 0);
}
// For the log: "preset 0, style 1, intensity 80%, tone 90%, structure 100%, skin 100%".
inline std::string Describe(const PassLook& l) {
  return "preset " + std::to_string(l.preset) + ", style " + std::to_string(l.style) + ", intensity " +
         std::to_string(l.intensity) + "%, tone " + std::to_string(l.tone) + "%, structure " +
         std::to_string(l.structure) + "%, skin " + std::to_string(l.skin) + "%";
}

}  // namespace mfgunlock::nr
