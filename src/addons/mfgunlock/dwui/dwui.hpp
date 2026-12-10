// SPDX-License-Identifier: MIT
// 1.12.2 (item 4): the floating panel's own renderer, Direct2D + DirectWrite (see dwui.cmake).
//
// Three units, joined only by this header (no ImGui type crosses it):
//   dwui_imgui.cpp   a private Dear ImGui: layout and input; its drawing is recorded into a Frame
//   dwui_fonts.cpp   DirectWrite fonts: the metrics that ImGui lays text out with, and the glyphs drawn
//   dwui_render.cpp  draws a Frame with Direct2D into straight-alpha BGRA pixels
// panel_window.inl drives a frame, uploads the pixels and shows them over the game through ReShade.
#pragma once

#include <cstdint>
#include <vector>

namespace mfgunlock::dwui {

// ---- A recorded frame ----
enum class OpKind : uint8_t { kFillRect, kStrokeRect, kLine, kPolyline, kFillPoly, kFillCircle, kStrokeCircle, kText };
// Rounded corners, as ImGui's ImDrawFlags_RoundCorners*.
enum Corner : uint8_t { kTopLeft = 1, kTopRight = 2, kBottomLeft = 4, kBottomRight = 8, kAllCorners = 15 };

struct Op {
  OpKind kind = OpKind::kFillRect;
  uint8_t weight = 0;     // text: 0 regular, 1 semibold
  uint8_t corners = 0;    // rects: Corner bits
  bool closed = false;    // polylines
  uint32_t color = 0;     // ImGui's packing: 0xAABBGGRR
  float clip[4]{};        // x0, y0, x1, y1
  float v[4]{};           // rects: x0 y0 x1 y1; lines: x0 y0 x1 y1; circles: cx cy r -; text: - baseline-top y, size -
  float rounding = 0.f;
  float thickness = 1.f;
  uint32_t first = 0;     // into Frame::points (polylines, polygons) or Frame::glyphs (text)
  uint32_t count = 0;
  int channel = 0;        // ordering inside ImGui's channel splits (dwui_imgui.cpp)
};
struct GlyphPos {
  uint32_t codepoint;
  float x;  // pen position
};
struct Frame {
  std::vector<Op> ops;
  std::vector<float> points;  // x, y pairs
  std::vector<GlyphPos> glyphs;
  float bounds[4]{};          // what the frame covers: x0, y0, x1, y1 (whole pixels)
  uint64_t hash = 0;          // of everything above: an unchanged frame is not drawn again
};

// ---- The private ImGui (dwui_imgui.cpp) ----
struct Input {
  float display[2]{};
  float delta_time = 1.f / 60.f;
  float mouse[2]{};
  bool mouse_down[5]{};
  float wheel = 0.f, wheel_h = 0.f;
  bool ctrl = false, shift = false, alt = false, super = false;
  // ImGui's named keys, from ImGuiKey_NamedKey_BEGIN: the same values in ReShade's ImGui and this one.
  static constexpr int kKeyCount = 160;
  bool keys[kKeyCount]{};
  std::vector<uint32_t> characters;
};
// Creates the context and its fonts (regular and semibold, DirectWrite). False if DirectWrite fails.
bool Init();
void Shutdown();
// The function table, with the layout of ReShade's imgui_function_table, that runs this ImGui.
const void* FunctionTable();
// A frame: Begin feeds the input and starts it at `font_px` body text; End finishes it and records it.
void BeginFrame(const Input& input, float font_px);
const Frame& EndFrame();
// Its two fonts, as ImFont* of this ImGui (opaque here), for PushFont.
void* RegularFont();
void* SemiboldFont();
// The text line height (ImGui's font size) for a body of `em_px` CSS pixels: ascent + descent of the font.
float LineHeightForEm(float em_px);
// A window's outer rectangle in this frame, by its ImGui name; false if it is not shown.
bool WindowRect(const char* name, float out[4]);
bool WantsTextInput();

// ---- Fonts (dwui_fonts.cpp) ----
namespace fonts {
bool Init();
void Shutdown();
// The family in use ("Inter", "Segoe UI Variable Text" or "Segoe UI").
const wchar_t* Family();
// Locale for fallback fonts (CJK glyph shapes differ between languages), e.g. L"ja-JP".
void SetLocale(const wchar_t* locale);
struct Metrics {
  float ascent;   // in em
  float descent;  // in em, positive
};
Metrics FaceMetrics(int weight);
// A codepoint's advance in em, from the primary face or a fallback one; false if no font has it.
bool Advance(int weight, uint32_t codepoint, float* advance_em);
bool HasGlyph(int weight, uint32_t codepoint);
// For the renderer: the DirectWrite face (IDWriteFontFace*) and glyph index, and the em scale of the face.
struct Glyph {
  void* face = nullptr;
  uint16_t index = 0;
  float advance_em = 0.f;
  float scale = 1.f;
};
bool Lookup(int weight, uint32_t codepoint, Glyph* out);
}  // namespace fonts

// ---- Direct2D (dwui_render.cpp) ----
// Draws the frame's area into `pixels` (width * height BGRA, straight alpha, top-down rows of width * 4).
bool Render(const Frame& frame, int x0, int y0, int width, int height, std::vector<uint8_t>& pixels);
void ShutdownRenderer();

}  // namespace mfgunlock::dwui
