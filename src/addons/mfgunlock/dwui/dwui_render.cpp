// SPDX-License-Identifier: MIT
// 1.12.2 (item 4): draws a recorded frame (dwui.hpp) with Direct2D and DirectWrite.
//
// Software Direct2D into a 32-bit DIB through a DC render target: no device of its own on the GPU and
// nothing shared with the game's, on every graphics API; panel_window.inl uploads the pixels. Text is
// drawn glyph by glyph at the positions ImGui measured (DrawGlyphRun with explicit advances), in
// grayscale antialiasing (ClearType can't blend over a transparent target).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "./dwui.hpp"

namespace mfgunlock::dwui {
namespace {

template <class T>
void Release(T*& p) {
  if (p != nullptr) p->Release();
  p = nullptr;
}

struct Target {
  ID2D1Factory* factory = nullptr;
  ID2D1DCRenderTarget* target = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  HDC dc = nullptr;
  HBITMAP bitmap = nullptr;
  HGDIOBJ previous = nullptr;
  void* bits = nullptr;
  int width = 0, height = 0;
};
Target g_target;

void FreeBitmap() {
  if (g_target.dc != nullptr && g_target.previous != nullptr) SelectObject(g_target.dc, g_target.previous);
  if (g_target.bitmap != nullptr) DeleteObject(g_target.bitmap);
  g_target.bitmap = nullptr;
  g_target.previous = nullptr;
  g_target.bits = nullptr;
  g_target.width = g_target.height = 0;
}

bool Prepare(int width, int height) {
  Target& t = g_target;
  if (t.factory == nullptr) {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &t.factory))) return false;
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.f, 96.f);
    if (FAILED(t.factory->CreateDCRenderTarget(&props, &t.target))) return false;
    if (FAILED(t.target->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 0.f), &t.brush))) return false;
    t.target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    t.target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    t.dc = CreateCompatibleDC(nullptr);
    if (t.dc == nullptr) return false;
  }
  if (t.width != width || t.height != height) {
    FreeBitmap();
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;  // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    t.bitmap = CreateDIBSection(t.dc, &info, DIB_RGB_COLORS, &t.bits, nullptr, 0);
    if (t.bitmap == nullptr) return false;
    t.previous = SelectObject(t.dc, t.bitmap);
    t.width = width;
    t.height = height;
  }
  const RECT rect{0, 0, width, height};
  return SUCCEEDED(t.target->BindDC(t.dc, &rect));
}

D2D1_COLOR_F Color(uint32_t c) {
  return D2D1::ColorF(static_cast<float>(c & 255) / 255.f, static_cast<float>((c >> 8) & 255) / 255.f,
                      static_cast<float>((c >> 16) & 255) / 255.f, static_cast<float>((c >> 24) & 255) / 255.f);
}

// A rectangle with any of its corners rounded (ImGui's flags), as a path; all four: Direct2D's own.
ID2D1Geometry* RoundedRect(float x0, float y0, float x1, float y1, float r, uint8_t corners) {
  ID2D1PathGeometry* path = nullptr;
  ID2D1GeometrySink* sink = nullptr;
  if (FAILED(g_target.factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) {
    Release(path);
    return nullptr;
  }
  const float tl = (corners & kTopLeft) ? r : 0.f, tr = (corners & kTopRight) ? r : 0.f;
  const float br = (corners & kBottomRight) ? r : 0.f, bl = (corners & kBottomLeft) ? r : 0.f;
  const auto arc = [&](float x, float y, float radius) {
    if (radius > 0.f)
      sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x, y), D2D1::SizeF(radius, radius), 0.f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                    D2D1_ARC_SIZE_SMALL));
  };
  sink->BeginFigure(D2D1::Point2F(x0 + tl, y0), D2D1_FIGURE_BEGIN_FILLED);
  sink->AddLine(D2D1::Point2F(x1 - tr, y0));
  arc(x1, y0 + tr, tr);
  sink->AddLine(D2D1::Point2F(x1, y1 - br));
  arc(x1 - br, y1, br);
  sink->AddLine(D2D1::Point2F(x0 + bl, y1));
  arc(x0, y1 - bl, bl);
  sink->AddLine(D2D1::Point2F(x0, y0 + tl));
  arc(x0 + tl, y0, tl);
  sink->EndFigure(D2D1_FIGURE_END_CLOSED);
  sink->Close();
  sink->Release();
  return path;
}

void DrawRect(const Op& op, bool fill) {
  ID2D1DCRenderTarget* rt = g_target.target;
  const float w = op.v[2] - op.v[0], h = op.v[3] - op.v[1];
  if (w <= 0.f || h <= 0.f) return;
  // As ImGui: the radius is at most half the side it rounds.
  const float r = (std::max)(0.f, (std::min)(op.rounding, (std::min)(w, h) * .5f));
  const D2D1_RECT_F rect = D2D1::RectF(op.v[0], op.v[1], op.v[2], op.v[3]);
  if (r <= 0.f || op.corners == 0) {
    if (fill) rt->FillRectangle(rect, g_target.brush);
    else rt->DrawRectangle(rect, g_target.brush, op.thickness);
  } else if (op.corners == kAllCorners) {
    const D2D1_ROUNDED_RECT rounded = D2D1::RoundedRect(rect, r, r);
    if (fill) rt->FillRoundedRectangle(rounded, g_target.brush);
    else rt->DrawRoundedRectangle(rounded, g_target.brush, op.thickness);
  } else if (ID2D1Geometry* geometry = RoundedRect(op.v[0], op.v[1], op.v[2], op.v[3], r, op.corners)) {
    if (fill) rt->FillGeometry(geometry, g_target.brush);
    else rt->DrawGeometry(geometry, g_target.brush, op.thickness);
    geometry->Release();
  }
}

void DrawPath(const Frame& frame, const Op& op, bool fill) {
  ID2D1PathGeometry* path = nullptr;
  ID2D1GeometrySink* sink = nullptr;
  if (FAILED(g_target.factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) {
    Release(path);
    return;
  }
  const float* p = frame.points.data() + static_cast<size_t>(op.first) * 2;
  sink->BeginFigure(D2D1::Point2F(p[0], p[1]), fill ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
  for (uint32_t i = 1; i < op.count; ++i) sink->AddLine(D2D1::Point2F(p[i * 2], p[i * 2 + 1]));
  sink->EndFigure(fill || op.closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
  sink->Close();
  sink->Release();
  if (fill) g_target.target->FillGeometry(path, g_target.brush);
  else g_target.target->DrawGeometry(path, g_target.brush, op.thickness);
  path->Release();
}

// A line of glyphs: runs of one face each, at ImGui's positions, on a whole-pixel baseline.
void DrawText(const Frame& frame, const Op& op) {
  if (op.count == 0) return;
  const auto metrics = fonts::FaceMetrics(op.weight);
  const float em = op.v[2] / (metrics.ascent + metrics.descent);
  const float baseline = std::round(op.v[1] + metrics.ascent * em);
  constexpr uint32_t kMax = 256;
  UINT16 indices[kMax];
  FLOAT advances[kMax];
  const GlyphPos* glyphs = frame.glyphs.data() + op.first;
  uint32_t i = 0;
  while (i < op.count) {
    fonts::Glyph first;
    if (!fonts::Lookup(op.weight, glyphs[i].codepoint, &first)) {
      ++i;
      continue;
    }
    const float run_x = glyphs[i].x;
    uint32_t n = 0;
    fonts::Glyph glyph = first;
    while (i < op.count && n < kMax) {
      if (n > 0 && (!fonts::Lookup(op.weight, glyphs[i].codepoint, &glyph) || glyph.face != first.face)) break;
      indices[n] = glyph.index;
      advances[n] = i + 1 < op.count ? glyphs[i + 1].x - glyphs[i].x : glyph.advance_em * em;
      ++n;
      ++i;
    }
    DWRITE_GLYPH_RUN run{};
    run.fontFace = static_cast<IDWriteFontFace*>(first.face);
    run.fontEmSize = em * first.scale;
    run.glyphCount = n;
    run.glyphIndices = indices;
    run.glyphAdvances = advances;
    g_target.target->DrawGlyphRun(D2D1::Point2F(run_x, baseline), &run, g_target.brush, DWRITE_MEASURING_MODE_NATURAL);
  }
}

}  // namespace

bool Render(const Frame& frame, int x0, int y0, int width, int height, std::vector<uint8_t>& pixels) {
  if (width <= 0 || height <= 0 || !Prepare(width, height)) return false;
  ID2D1DCRenderTarget* rt = g_target.target;
  rt->BeginDraw();
  rt->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
  rt->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(-x0), static_cast<float>(-y0)));
  float clip[4] = {0.f, 0.f, -1.f, -1.f};
  bool clipped = false;
  for (const Op& op : frame.ops) {
    if (!clipped || std::memcmp(clip, op.clip, sizeof(clip)) != 0) {
      if (clipped) rt->PopAxisAlignedClip();
      std::memcpy(clip, op.clip, sizeof(clip));
      rt->PushAxisAlignedClip(D2D1::RectF(clip[0], clip[1], clip[2], clip[3]), D2D1_ANTIALIAS_MODE_ALIASED);
      clipped = true;
    }
    if (clip[2] <= clip[0] || clip[3] <= clip[1]) continue;
    g_target.brush->SetColor(Color(op.color));
    switch (op.kind) {
      case OpKind::kFillRect: DrawRect(op, true); break;
      case OpKind::kStrokeRect: DrawRect(op, false); break;
      case OpKind::kLine:
        rt->DrawLine(D2D1::Point2F(op.v[0], op.v[1]), D2D1::Point2F(op.v[2], op.v[3]), g_target.brush, op.thickness);
        break;
      case OpKind::kPolyline: DrawPath(frame, op, false); break;
      case OpKind::kFillPoly: DrawPath(frame, op, true); break;
      case OpKind::kFillCircle:
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(op.v[0], op.v[1]), op.v[2], op.v[2]), g_target.brush);
        break;
      case OpKind::kStrokeCircle:
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(op.v[0], op.v[1]), op.v[2], op.v[2]), g_target.brush, op.thickness);
        break;
      case OpKind::kText: DrawText(frame, op); break;
    }
  }
  if (clipped) rt->PopAxisAlignedClip();
  rt->SetTransform(D2D1::Matrix3x2F::Identity());
  if (FAILED(rt->EndDraw())) return false;
  GdiFlush();
  // Premultiplied BGRA to straight alpha, as ReShade's ImGui blends.
  const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
  pixels.resize(count * 4);
  const auto* src = static_cast<const uint8_t*>(g_target.bits);
  uint8_t* dst = pixels.data();
  for (size_t i = 0; i < count; ++i, src += 4, dst += 4) {
    const uint32_t a = src[3];
    if (a == 0) {
      std::memset(dst, 0, 4);
    } else if (a == 255) {
      std::memcpy(dst, src, 4);
    } else {
      dst[0] = static_cast<uint8_t>((std::min)(255u, (src[0] * 255u + a / 2) / a));
      dst[1] = static_cast<uint8_t>((std::min)(255u, (src[1] * 255u + a / 2) / a));
      dst[2] = static_cast<uint8_t>((std::min)(255u, (src[2] * 255u + a / 2) / a));
      dst[3] = static_cast<uint8_t>(a);
    }
  }
  return true;
}

void ShutdownRenderer() {
  FreeBitmap();
  if (g_target.dc != nullptr) DeleteDC(g_target.dc);
  g_target.dc = nullptr;
  Release(g_target.brush);
  Release(g_target.target);
  Release(g_target.factory);
}

}  // namespace mfgunlock::dwui
