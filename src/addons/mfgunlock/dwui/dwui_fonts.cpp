// SPDX-License-Identifier: MIT
// 1.12.2 (item 4): DirectWrite fonts for the floating panel (dwui.hpp).
//
// One family in two weights, 400 and 600: Inter when it is installed (the design's font), otherwise
// Segoe UI Variable Text (Windows 11) or Segoe UI. A variable family is used only when DirectWrite gives
// its semibold instance its own advances; otherwise text measured as regular would be drawn wider.
// Codepoints the family lacks (Japanese, Korean, Chinese, symbols) come from the system's fallback,
// for the panel's language. ImGui lays out with exactly these advances and the renderer draws these
// glyphs at those positions, so text drawn by Direct2D lands where ImGui placed it.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <dwrite_2.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "./dwui.hpp"

namespace mfgunlock::dwui::fonts {
namespace {

template <class T>
void Release(T*& p) {
  if (p != nullptr) p->Release();
  p = nullptr;
}

// The text DirectWrite's fallback analyzes: one codepoint, in the panel's locale.
class OneCharSource final : public IDWriteTextAnalysisSource {
 public:
  OneCharSource(const wchar_t* text, UINT32 length, const wchar_t* locale) : text_(text), length_(length), locale_(locale) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (id == __uuidof(IUnknown) || id == __uuidof(IDWriteTextAnalysisSource)) {
      *out = this;
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }  // on the stack
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE GetTextAtPosition(UINT32 position, const WCHAR** text, UINT32* length) override {
    *text = position < length_ ? text_ + position : nullptr;
    *length = position < length_ ? length_ - position : 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTextBeforePosition(UINT32 position, const WCHAR** text, UINT32* length) override {
    *text = position > 0 && position <= length_ ? text_ : nullptr;
    *length = position <= length_ ? position : 0;
    return S_OK;
  }
  DWRITE_READING_DIRECTION STDMETHODCALLTYPE GetParagraphReadingDirection() override {
    return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
  }
  HRESULT STDMETHODCALLTYPE GetLocaleName(UINT32, UINT32* length, const WCHAR** locale) override {
    *locale = locale_;
    *length = length_;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetNumberSubstitution(UINT32, UINT32* length, IDWriteNumberSubstitution** out) override {
    *out = nullptr;
    *length = length_;
    return S_OK;
  }

 private:
  const wchar_t* text_;
  UINT32 length_;
  const wchar_t* locale_;
};

struct Face {
  IDWriteFontFace* face = nullptr;
  float units_per_em = 1.f;
};

struct State {
  IDWriteFactory2* factory = nullptr;
  IDWriteFontCollection* collection = nullptr;
  IDWriteFontFallback* fallback = nullptr;
  std::wstring family;
  Face primary[2];
  Metrics metrics[2]{};
  std::wstring locale = L"en-US";
  std::vector<IDWriteFontFace*> fallback_faces;  // kept for the cached glyphs
  std::unordered_map<uint64_t, Glyph> cache;     // (weight << 32) | codepoint; face null: none has it
};
State* g_state = nullptr;

constexpr DWRITE_FONT_WEIGHT kWeights[2] = {DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_WEIGHT_SEMI_BOLD};

bool OpenFace(IDWriteFontCollection* collection, const wchar_t* family, DWRITE_FONT_WEIGHT weight, Face* out) {
  UINT32 index = 0;
  BOOL exists = FALSE;
  if (FAILED(collection->FindFamilyName(family, &index, &exists)) || !exists) return false;
  IDWriteFontFamily* font_family = nullptr;
  IDWriteFont* font = nullptr;
  bool ok = SUCCEEDED(collection->GetFontFamily(index, &font_family)) &&
            SUCCEEDED(font_family->GetFirstMatchingFont(weight, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font)) &&
            SUCCEEDED(font->CreateFontFace(&out->face));
  Release(font);
  Release(font_family);
  if (!ok) return false;
  DWRITE_FONT_METRICS metrics{};
  out->face->GetMetrics(&metrics);
  out->units_per_em = static_cast<float>(metrics.designUnitsPerEm);
  return true;
}

float DesignAdvance(IDWriteFontFace* face, uint16_t index) {
  DWRITE_GLYPH_METRICS metrics{};
  if (FAILED(face->GetDesignGlyphMetrics(&index, 1, &metrics, FALSE))) return 0.f;
  return static_cast<float>(metrics.advanceWidth);
}

uint16_t GlyphIndex(IDWriteFontFace* face, uint32_t codepoint) {
  UINT16 index = 0;
  const UINT32 cp = codepoint;
  if (FAILED(face->GetGlyphIndices(&cp, 1, &index))) return 0;
  return index;
}

// The semibold instance really is wider than the regular one: its own advances.
bool WeightsDiffer(const Face* faces) {
  const uint32_t probe[] = {'W', 'M', 'a', 'e', '0'};
  float regular = 0.f, semibold = 0.f;
  for (const uint32_t cp : probe) {
    regular += DesignAdvance(faces[0].face, GlyphIndex(faces[0].face, cp)) / faces[0].units_per_em;
    semibold += DesignAdvance(faces[1].face, GlyphIndex(faces[1].face, cp)) / faces[1].units_per_em;
  }
  return semibold > regular * 1.005f;
}

bool ChooseFamily(State& s) {
  const wchar_t* const kFamilies[] = {L"Inter", L"Segoe UI Variable Text", L"Segoe UI"};
  for (const wchar_t* family : kFamilies) {
    Face faces[2];
    if (!OpenFace(s.collection, family, kWeights[0], &faces[0]) || !OpenFace(s.collection, family, kWeights[1], &faces[1])) {
      Release(faces[0].face);
      Release(faces[1].face);
      continue;
    }
    // Segoe UI is the last resort: kept even if its weights measured alike.
    if (!WeightsDiffer(faces) && family != kFamilies[2]) {
      Release(faces[0].face);
      Release(faces[1].face);
      continue;
    }
    s.family = family;
    for (int w = 0; w < 2; ++w) {
      s.primary[w] = faces[w];
      DWRITE_FONT_METRICS m{};
      faces[w].face->GetMetrics(&m);
      s.metrics[w].ascent = static_cast<float>(m.ascent) / faces[w].units_per_em;
      s.metrics[w].descent = static_cast<float>(m.descent) / faces[w].units_per_em;
    }
    return true;
  }
  return false;
}

// The glyph for a codepoint: the family's own, else the system fallback's (cached either way).
const Glyph* Find(int weight, uint32_t codepoint) {
  State& s = *g_state;
  weight = weight != 0 ? 1 : 0;
  const uint64_t key = (static_cast<uint64_t>(weight) << 32) | codepoint;
  if (const auto it = s.cache.find(key); it != s.cache.end()) return it->second.face != nullptr ? &it->second : nullptr;
  Glyph glyph;
  const Face& primary = s.primary[weight];
  if (const uint16_t index = GlyphIndex(primary.face, codepoint); index != 0) {
    glyph.face = primary.face;
    glyph.index = index;
    glyph.advance_em = DesignAdvance(primary.face, index) / primary.units_per_em;
  } else if (s.fallback != nullptr && codepoint >= 32) {
    wchar_t text[2]{};
    UINT32 length = 1;
    if (codepoint >= 0x10000) {
      text[0] = static_cast<wchar_t>(0xD800 + ((codepoint - 0x10000) >> 10));
      text[1] = static_cast<wchar_t>(0xDC00 + ((codepoint - 0x10000) & 0x3FF));
      length = 2;
    } else {
      text[0] = static_cast<wchar_t>(codepoint);
    }
    OneCharSource source(text, length, s.locale.c_str());
    UINT32 mapped_length = 0;
    IDWriteFont* font = nullptr;
    FLOAT scale = 1.f;
    if (SUCCEEDED(s.fallback->MapCharacters(&source, 0, length, s.collection, s.family.c_str(), kWeights[weight],
                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, &mapped_length, &font,
                                            &scale)) &&
        font != nullptr) {
      IDWriteFontFace* face = nullptr;
      if (SUCCEEDED(font->CreateFontFace(&face))) {
        if (const uint16_t index = GlyphIndex(face, codepoint); index != 0) {
          DWRITE_FONT_METRICS m{};
          face->GetMetrics(&m);
          glyph.face = face;
          glyph.index = index;
          glyph.scale = scale;
          glyph.advance_em = DesignAdvance(face, index) / static_cast<float>(m.designUnitsPerEm) * scale;
          s.fallback_faces.push_back(face);
        } else {
          face->Release();
        }
      }
      font->Release();
    }
  }
  const auto inserted = s.cache.emplace(key, glyph).first;
  return inserted->second.face != nullptr ? &inserted->second : nullptr;
}

}  // namespace

bool Init() {
  if (g_state != nullptr) return true;
  auto state = std::make_unique<State>();
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2),
                                 reinterpret_cast<IUnknown**>(&state->factory))) ||
      FAILED(state->factory->GetSystemFontCollection(&state->collection, FALSE)) || !ChooseFamily(*state)) {
    Release(state->collection);
    Release(state->factory);
    return false;
  }
  state->factory->GetSystemFontFallback(&state->fallback);  // Windows 8.1 and later; without it, no CJK
  g_state = state.release();
  return true;
}

void Shutdown() {
  if (g_state == nullptr) return;
  State& s = *g_state;
  for (IDWriteFontFace*& face : s.fallback_faces) Release(face);
  for (Face& face : s.primary) Release(face.face);
  Release(s.fallback);
  Release(s.collection);
  Release(s.factory);
  delete g_state;
  g_state = nullptr;
}

const wchar_t* Family() { return g_state != nullptr ? g_state->family.c_str() : L""; }

void SetLocale(const wchar_t* locale) {
  if (g_state == nullptr || locale == nullptr || g_state->locale == locale) return;
  g_state->locale = locale;
  // Fallback choices depend on it; the family's own glyphs don't, but one clear keeps this simple.
  g_state->cache.clear();
}

Metrics FaceMetrics(int weight) { return g_state != nullptr ? g_state->metrics[weight != 0 ? 1 : 0] : Metrics{.9f, .25f}; }

bool Advance(int weight, uint32_t codepoint, float* advance_em) {
  if (g_state == nullptr) return false;
  const Glyph* glyph = Find(weight, codepoint);
  if (glyph == nullptr) return false;
  *advance_em = glyph->advance_em;
  return true;
}

bool HasGlyph(int weight, uint32_t codepoint) { return g_state != nullptr && Find(weight, codepoint) != nullptr; }

bool Lookup(int weight, uint32_t codepoint, Glyph* out) {
  if (g_state == nullptr) return false;
  const Glyph* glyph = Find(weight, codepoint);
  if (glyph == nullptr) return false;
  *out = *glyph;
  return true;
}

}  // namespace mfgunlock::dwui::fonts
