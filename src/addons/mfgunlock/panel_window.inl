// SPDX-License-Identifier: MIT
// 1.12.2 (item 4, stage 1): MFG Unlock's own floating window, outside ReShade's menu, in the style of
// Lecram's DLSS 5 panel: a sidebar of pages with icons, the panel's pages on the right; glass with a blur and
// blue accents, from the approved design.
// The ReShade tab stays; both draw the same pages (DrawPanel in addon_overlay.inl), each with its own page.
//
// Drawn through ReShade's reshade_overlay event, registered the first time the window opens (until then
// ReShade builds no ImGui frame for it). While open it takes the mouse and keyboard from the game
// (block_input_next_frame) and draws ImGui's cursor. Shortcut: [Panel] WindowModifier + WindowKey
// (Ctrl+Home by default; not F10, Windows' system menu key, which can swallow presses), read with GetAsyncKeyState like the performance overlay's; it, Esc and the close button close it.
// Included by addon.cpp after addon_overlay.inl.

namespace panelwin {  // inside addon.cpp's anonymous namespace
namespace adv = mfgunlock::ui::advanced;
namespace ui = mfgunlock::ui;
namespace internal {
inline int Setting(size_t index) { return _wtoi(adv::Current(adv::kPanelWindow[index]).c_str()); }
inline bool Enabled() { return Setting(0) != 0; }
inline std::atomic_bool g_open{false};
inline std::atomic_bool g_registered{false};
inline bool g_first_frame = true;
// The window takes the game's input only once no key is held (TakeInput).
inline bool g_input_taken = false;
inline ULONGLONG g_opened_ms = 0;  // at most a second of waiting
inline bool NoKeyHeld() {
  for (int key = VK_BACK; key <= 0xFE; ++key)
    if ((GetAsyncKeyState(key) & 0x8000) != 0) return false;
  return true;
}

inline std::string ShortcutName() { return adv::KeyName(Setting(1), Setting(2)); }

// The shortcut's modifier, exactly: with none set, none of Shift, Ctrl and Alt may be held (Shift+F10 is
// the performance overlay's).
template <typename Down>
inline bool ModifierMatches(Down down) {
  const int modifiers[] = {0, VK_SHIFT, VK_CONTROL, VK_MENU};
  const int modifier = modifiers[std::clamp(Setting(2), 0, 3)];
  if (modifier != 0) return down(modifier);
  return !down(VK_SHIFT) && !down(VK_CONTROL) && !down(VK_MENU);
}
// One toggle per press, however many paths see it (two runtimes, the overlay and the present events).
inline bool ShortcutDebounce() {
  static std::atomic<ULONGLONG> last_ms{0};
  const ULONGLONG now = GetTickCount64();
  ULONGLONG last = last_ms.load();
  return now - last >= 250 && last_ms.compare_exchange_strong(last, now);
}
// The shortcut's key as last seen down; set by RuntimeShortcutPressed too, so a press that closed the
// window does not open it again once ReShade gives GetAsyncKeyState back.
inline std::atomic_bool g_shortcut_down{false};
// While the window holds the input, ReShade's GetAsyncKeyState hook answers "up" for every key, ours too:
// then the runtime's own key state, which it keeps while blocking, tells.
inline bool RuntimeShortcutPressed(reshade::api::effect_runtime* runtime) {
  const int key = Setting(1);
  if (adv::Capturing()) return false;  // a shortcut being set in the panel
  if (key <= 0 || key > 254 || !runtime->is_key_pressed(static_cast<uint32_t>(key))) return false;
  if (!ModifierMatches([runtime](int vk) { return runtime->is_key_down(static_cast<uint32_t>(vk)); })) return false;
  g_shortcut_down.store(true);
  return ShortcutDebounce();
}
inline bool ShortcutPressed() {
  const int key = Setting(1);
  if (key <= 0 || key > 254) return false;
  const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
  if (g_shortcut_down.exchange(down) || !down || adv::Capturing()) return false;
  DWORD owner = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &owner);
  if (owner != GetCurrentProcessId()) return false;
  if (!ModifierMatches([](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; })) return false;
  return ShortcutDebounce();
}

// ---- The blur behind the window (the approved design: glass with an 18 px blur and a 55 % tint) ----
// ImGui has no backdrop filter, so: while the window is open, each frame the back buffer (the game with
// ReShade's effects, before ImGui is drawn on it) is copied into a texture with a few smaller levels
// (mipmaps, made by ReShade's generate_mipmaps on every API), and the window draws its 1/8 level nine
// times, a texel apart, each over the last at 1/n opacity: the average of the nine, a soft blur. Recorded
// on the runtime's immediate command list in the overlay event, so it runs before ImGui's own drawing.
// Freed when the window closes and when the runtime goes away. Where the back buffer can't be copied
// (multisampled, no alpha channel, OpenGL / D3D9, or no typed UAV for D3D12's mipmaps) the window keeps
// a plain, less transparent tint instead.
// HDR: ReShade draws ImGui's colours as sRGB and converts them for the swap chain (PQ or scRGB, at its
// overlay brightness), so the 1/8 level, already encoded, would be converted twice (dark, harsh). There
// ReShade's ImGui shader converts only the vertex colour and multiplies the texture into it as it is
// (res/shaders/imgui_ps_4_0.hlsl): a white vertex becomes the overlay's white, encoded. A compute pass
// (panel_backdrop.hlsl) divides the 1/8 level by that encoded white into a float copy, so the draw puts
// back the frame's own values, as bright as the scene around the window. D3D11 and D3D12 only (Vulkan
// in HDR keeps the tint), and only where the colour space is known.
inline constexpr uint32_t kBlurLevel = 3;  // 1/8 of the screen
struct Backdrop {
  reshade::api::effect_runtime* runtime = nullptr;
  reshade::api::resource texture{};
  reshade::api::resource_view all_levels{}, blurred{};
  uint32_t width = 0, height = 0;
  reshade::api::format format = reshade::api::format::unknown;
  bool unsupported = false;
  int mode = 0;  // 0 SDR; 1 scRGB, 2 HDR10: divided by the overlay's white into `sdr`
  reshade::api::resource sdr{};  // HDR: RGBA16F (the values pass 1)
  reshade::api::resource_view sdr_srv{}, sdr_uav{};
  uint32_t sdr_width = 0, sdr_height = 0;
};
inline Backdrop g_backdrop;

// The colour space of the last swap chain ReShade's present event showed (reshade::api::color_space).
inline std::atomic<int> g_present_space{0};
// 0: no decoding; 1 scRGB; 2 HDR10; -1: HDR in a colour space this can't decode (no blur).
inline int BackdropMode(reshade::api::effect_runtime* runtime, reshade::api::format typeless) {
  using reshade::api::color_space;
  int space = -1;
#if defined(MFGUNLOCK_NATIVE_XEMFG)
  space = mfgunlock::xemfg::native::FinalColorSpace(runtime);  // XeMFG's own runtime
#endif
  if (space < 0) space = g_present_space.load(std::memory_order_relaxed);
  if (space == static_cast<int>(color_space::extended_srgb_linear)) return 1;
  if (space == static_cast<int>(color_space::hdr10_st2084)) return 2;
  if (space == static_cast<int>(color_space::srgb_nonlinear)) return 0;
  const bool hdr_format = typeless == reshade::api::format::r16g16b16a16_typeless ||
                          typeless == reshade::api::format::r10g10b10a2_typeless;
  return hdr_format ? -1 : 0;
}

// The decoding pass, made once per device.
struct HdrPass {
  reshade::api::device* device = nullptr;
  reshade::api::pipeline_layout layout{};
  reshade::api::pipeline pipeline{};
  bool failed = false;
  // `compose`: the Direct2D panel's image over the blur (the frame's levels, the image, the result).
  reshade::api::pipeline_layout compose_layout{};
  reshade::api::pipeline compose{};
  bool compose_failed = true;
};
inline HdrPass g_hdr_pass;
inline bool EnsureHdrPass(reshade::api::device* dev) {
  using namespace reshade::api;
  HdrPass& p = g_hdr_pass;
  if (p.device == dev) return !p.failed;
  p = {};  // another device: the last one's objects went with it
  p.device = dev;
  const device_api api = dev->get_api();
  p.failed = api != device_api::d3d11 && api != device_api::d3d12;
  if (!p.failed) {
    descriptor_range ranges[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      ranges[i].count = 1;
      ranges[i].array_size = 1;
      ranges[i].visibility = shader_stage::all_compute;
      ranges[i].type = i == 0 ? descriptor_type::shader_resource_view : descriptor_type::unordered_access_view;
    }
    constant_range push{};
    push.count = 4;
    push.visibility = shader_stage::all_compute;
    const pipeline_layout_param params[3] = {pipeline_layout_param(1, &ranges[0]), pipeline_layout_param(1, &ranges[1]),
                                             pipeline_layout_param(push)};
    shader_desc cs{};
    cs.code = g_panel_backdrop_cs;
    cs.code_size = sizeof(g_panel_backdrop_cs);
    const pipeline_subobject sub{pipeline_subobject_type::compute_shader, 1, &cs};
    p.failed = !dev->create_pipeline_layout(3, params, &p.layout) || !dev->create_pipeline(p.layout, 1, &sub, &p.pipeline);
    descriptor_range compose_ranges[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
      compose_ranges[i].count = 1;
      compose_ranges[i].array_size = 1;
      compose_ranges[i].visibility = shader_stage::all_compute;
      compose_ranges[i].type = i < 2 ? descriptor_type::shader_resource_view : descriptor_type::unordered_access_view;
    }
    compose_ranges[1].dx_register_index = 1;  // t1: the image
    constant_range compose_constants{};
    compose_constants.count = 20;
    compose_constants.visibility = shader_stage::all_compute;
    const pipeline_layout_param compose_params[4] = {
        pipeline_layout_param(1, &compose_ranges[0]), pipeline_layout_param(1, &compose_ranges[1]),
        pipeline_layout_param(1, &compose_ranges[2]), pipeline_layout_param(compose_constants)};
    shader_desc compose_cs{};
    compose_cs.code = g_panel_compose_cs;
    compose_cs.code_size = sizeof(g_panel_compose_cs);
    const pipeline_subobject compose_sub{pipeline_subobject_type::compute_shader, 1, &compose_cs};
    p.compose_failed = p.failed || !dev->create_pipeline_layout(4, compose_params, &p.compose_layout) ||
                       !dev->create_pipeline(p.compose_layout, 1, &compose_sub, &p.compose);
  }
  reshade::log::message(p.failed ? reshade::log::level::warning : reshade::log::level::info,
                        p.failed ? "mfgunlock: floating panel: no HDR blur on this device (no decoding pass)."
                                 : "mfgunlock: floating panel: HDR blur pass ready.");
  return !p.failed;
}
inline float OverlayWhite(reshade::api::effect_runtime* runtime) {
  char text[32]{};
  size_t size = sizeof(text);
  if (!reshade::get_config_value(runtime, "STYLE", "HdrOverlayBrightness", text, &size)) return 203.f;  // ReShade's default
  const float value = std::strtof(text, nullptr);
  return value >= 1.f ? value : 203.f;
}

inline void FreeBackdrop(bool wait_for_gpu) {
  Backdrop& b = g_backdrop;
  if (b.runtime != nullptr && b.texture != 0) {
    reshade::api::device* const device = b.runtime->get_device();
    if (wait_for_gpu) b.runtime->get_command_queue()->wait_idle();  // the last frame still reads it
    if (b.blurred != 0) device->destroy_resource_view(b.blurred);
    if (b.all_levels != 0) device->destroy_resource_view(b.all_levels);
    device->destroy_resource(b.texture);
    if (b.sdr_srv != 0) device->destroy_resource_view(b.sdr_srv);
    if (b.sdr_uav != 0) device->destroy_resource_view(b.sdr_uav);
    if (b.sdr != 0) device->destroy_resource(b.sdr);
  }
  b = {};
}

// Copies this frame and makes its smaller levels; returns the 1/8 level's view, or 0 without a blur.
inline reshade::api::resource_view CaptureBackdrop(reshade::api::effect_runtime* runtime) {
  using namespace reshade::api;
  Backdrop& b = g_backdrop;
  device* const dev = runtime->get_device();
  const resource back_buffer = runtime->get_current_back_buffer();
  if (dev == nullptr || back_buffer == 0) return {};
  const resource_desc desc = dev->get_resource_desc(back_buffer);
  const format typeless = format_to_typeless(desc.texture.format);
  int mode = BackdropMode(runtime, typeless);
  if (mode > 0 && !EnsureHdrPass(dev)) mode = -1;
  if (mode < 0) {  // HDR that can't be decoded here: the plain tint
    if (b.texture != 0) FreeBackdrop(true);
    return {};
  }
  if (b.runtime != runtime || b.width != desc.texture.width || b.height != desc.texture.height || b.format != typeless ||
      b.mode != mode) {
    FreeBackdrop(b.texture != 0);
    b.runtime = runtime;
    b.width = desc.texture.width;
    b.height = desc.texture.height;
    b.format = typeless;
    const device_api api = dev->get_api();
    const format typed = format_to_default_typed(desc.texture.format, 0);  // not sRGB: drawn back as read
    b.unsupported = desc.texture.samples > 1 || desc.texture.width < 64 || desc.texture.height < 64 ||
                    (api != device_api::d3d10 && api != device_api::d3d11 && api != device_api::d3d12 &&
                     api != device_api::vulkan) ||
                    typed == format::r8g8b8x8_unorm || typed == format::b8g8r8x8_unorm ||
                    (api == device_api::d3d12 && !dev->check_format_support(typed, resource_usage::unordered_access));
    if (!b.unsupported) {
      const resource_desc texture_desc(desc.texture.width, desc.texture.height, 1, kBlurLevel + 1, typeless, 1,
                                       memory_heap::gpu_only,
                                       resource_usage::shader_resource | resource_usage::copy_dest |
                                           resource_usage::copy_source | resource_usage::render_target,
                                       resource_flags::generate_mipmaps);
      resource texture{};
      resource_view all_levels{}, blurred{};
      const bool made =
          dev->create_resource(texture_desc, nullptr, resource_usage::shader_resource, &texture) &&
          dev->create_resource_view(texture, resource_usage::shader_resource,
                                    resource_view_desc(resource_view_type::texture_2d, typed, 0, kBlurLevel + 1, 0, 1),
                                    &all_levels) &&
          dev->create_resource_view(texture, resource_usage::shader_resource,
                                    resource_view_desc(resource_view_type::texture_2d, typed, kBlurLevel, 1, 0, 1),
                                    &blurred);
      if (made) {
        b.texture = texture;
        b.all_levels = all_levels;
        b.blurred = blurred;
        b.mode = mode;
        if (mode > 0) {
          b.sdr_width = std::max(1u, desc.texture.width >> kBlurLevel);
          b.sdr_height = std::max(1u, desc.texture.height >> kBlurLevel);
          constexpr format kFloat = format::r16g16b16a16_float;
          const resource_desc sdr_desc(b.sdr_width, b.sdr_height, 1, 1, kFloat, 1, memory_heap::gpu_only,
                                       resource_usage::shader_resource | resource_usage::unordered_access);
          if (!dev->create_resource(sdr_desc, nullptr, resource_usage::shader_resource, &b.sdr) ||
              !dev->create_resource_view(b.sdr, resource_usage::shader_resource, resource_view_desc(kFloat), &b.sdr_srv) ||
              !dev->create_resource_view(b.sdr, resource_usage::unordered_access, resource_view_desc(kFloat), &b.sdr_uav)) {
            b.unsupported = true;  // FreeBackdrop takes what was made
          }
        }
      } else {
        if (blurred != 0) dev->destroy_resource_view(blurred);
        if (all_levels != 0) dev->destroy_resource_view(all_levels);
        if (texture != 0) dev->destroy_resource(texture);
        b.unsupported = true;
      }
    }
    reshade::log::message(reshade::log::level::info, b.unsupported ? "mfgunlock: floating panel without blur (back buffer can't be copied)."
                                                     : mode == 1 ? "mfgunlock: floating panel blur ready (scRGB, decoded)."
                                                     : mode == 2 ? "mfgunlock: floating panel blur ready (HDR10, decoded)."
                                                                 : "mfgunlock: floating panel blur ready.");
  }
  if (b.unsupported || b.texture == 0) return {};
  command_list* const cmd = runtime->get_command_queue()->get_immediate_command_list();
  const resource resources[2] = {back_buffer, b.texture};
  const resource_usage before[2] = {resource_usage::present, resource_usage::shader_resource};
  const resource_usage during[2] = {resource_usage::copy_source, resource_usage::copy_dest};
  cmd->barrier(2, resources, before, during);
  cmd->copy_texture_region(back_buffer, 0, nullptr, b.texture, 0, nullptr);
  cmd->barrier(2, resources, during, before);
  cmd->generate_mipmaps(b.all_levels);  // leaves it readable by shaders again
  if (b.mode <= 0) return b.blurred;
  // HDR: the 1/8 level divided by the overlay's white, encoded.
  const HdrPass& pass = g_hdr_pass;
  cmd->barrier(b.sdr, resource_usage::shader_resource, resource_usage::unordered_access);
  cmd->bind_pipeline(pipeline_stage::all_compute, pass.pipeline);
  cmd->push_descriptors(shader_stage::all_compute, pass.layout, 0,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::shader_resource_view, &b.blurred});
  cmd->push_descriptors(shader_stage::all_compute, pass.layout, 1,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::unordered_access_view, &b.sdr_uav});
  const float white = OverlayWhite(runtime);
  uint32_t constants[4] = {static_cast<uint32_t>(b.mode), 0, 0, 0};
  std::memcpy(&constants[1], &white, sizeof(white));
  cmd->push_constants(shader_stage::all_compute, pass.layout, 2, 0, 4, constants);
  cmd->dispatch((b.sdr_width + 7) / 8, (b.sdr_height + 7) / 8, 1);
  if (dev->get_api() == device_api::d3d11) {  // D3D11 would not bind it for reading while it is a UAV
    const resource_view none{};
    cmd->push_descriptors(shader_stage::all_compute, pass.layout, 1,
                          descriptor_table_update{{}, 0, 0, 1, descriptor_type::unordered_access_view, &none});
  }
  cmd->barrier(b.sdr, resource_usage::unordered_access, resource_usage::shader_resource);
  return b.sdr_srv;
}

// The nine offset draws of the 1/8 level, under the window's tint.
inline void DrawBackdrop(ImDrawList* draw, reshade::api::resource_view view, ImVec2 min, ImVec2 max, float rounding) {
  const Backdrop& b = g_backdrop;
  const ImVec2 origin(0.f, 0.f);  // ReShade draws ImGui with the display at the origin
  const float sx = 1.f / static_cast<float>(b.width), sy = 1.f / static_cast<float>(b.height);
  const ImVec2 uv0((min.x - origin.x) * sx, (min.y - origin.y) * sy), uv1((max.x - origin.x) * sx, (max.y - origin.y) * sy);
  const float tx = static_cast<float>(1u << kBlurLevel) * sx, ty = static_cast<float>(1u << kBlurLevel) * sy;
  int n = 0;
  for (int y = -1; y <= 1; ++y) {
    for (int x = -1; x <= 1; ++x) {
      ++n;
      const ImVec2 offset(static_cast<float>(x) * tx, static_cast<float>(y) * ty);
      draw->AddImageRounded(ImTextureRef(static_cast<ImTextureID>(view.handle)), min, max,
                            ImVec2(uv0.x + offset.x, uv0.y + offset.y), ImVec2(uv1.x + offset.x, uv1.y + offset.y),
                            IM_COL32(255, 255, 255, static_cast<int>(255.f / static_cast<float>(n) + .5f)), rounding,
                            ImDrawFlags_RoundCornersAll);
    }
  }
}

// ---- Sidebar ----
// Icons from the approved design, drawn with lines on its 20-unit grid: a gear, sliders, a mouse, "NR"
// and a pulse line (no icon font is needed, in ReShade's ImGui or the Direct2D renderer).
enum class Icon { kGear, kSliders, kMouse, kNr, kPulse };
struct SidebarPage {
  UiPage page;
  Icon icon;
  Str label;
};
inline const SidebarPage kPages[] = {
    {UiPage::General, Icon::kGear, Str::kGeneral_fd0b},   {UiPage::Quality, Icon::kSliders, Str::kQuality_bec6},
    {UiPage::Latency, Icon::kMouse, Str::kLatency_5ef9},  {UiPage::Dlss5, Icon::kNr, Str::kDlss5Tab_n0},
    {UiPage::Support, Icon::kPulse, Str::kDiagnostics_1397},
};

// Draws a line icon centered at `center`, `size` pixels tall; `back` fills the sliders' knobs.
inline void DrawLineIcon(ImDrawList* draw, Icon kind, ImVec2 center, float size, ImU32 color, ImU32 back) {
  const float unit = size / 20.f;
  const float thickness = (std::max)(1.f, unit * 1.6f);
  const auto at = [&](float x, float y) { return ImVec2(center.x + (x - 10.f) * unit, center.y + (y - 10.f) * unit); };
  switch (kind) {
    case Icon::kGear: {
      // Eight teeth around a ring, and the hub.
      constexpr int kTeeth = 8;
      constexpr float kPi = 3.14159265f;
      ImVec2 outline[kTeeth * 4];
      for (int t = 0; t < kTeeth; ++t) {
        const float base = static_cast<float>(t) * 2.f * kPi / kTeeth;
        const float angles[4] = {base - .30f, base - .17f, base + .17f, base + .30f};
        const float radii[4] = {6.1f, 8.4f, 8.4f, 6.1f};
        for (int k = 0; k < 4; ++k)
          outline[t * 4 + k] = at(10.f + std::cos(angles[k]) * radii[k], 10.f + std::sin(angles[k]) * radii[k]);
      }
      draw->AddPolyline(outline, kTeeth * 4, color, ImDrawFlags_Closed, thickness);
      draw->AddCircle(at(10.f, 10.f), 2.6f * unit, color, 0, thickness);
      return;
    }
    case Icon::kSliders: {
      const float rows[3] = {6.f, 10.f, 14.f}, knobs[3] = {7.f, 13.f, 9.f};
      for (int i = 0; i < 3; ++i) draw->AddLine(at(3.f, rows[i]), at(17.f, rows[i]), color, thickness);
      for (int i = 0; i < 3; ++i) {
        draw->AddCircleFilled(at(knobs[i], rows[i]), 1.9f * unit, back);
        draw->AddCircle(at(knobs[i], rows[i]), 1.9f * unit, color, 0, thickness);
      }
      return;
    }
    case Icon::kMouse:
      draw->AddRect(at(5.5f, 2.5f), at(14.5f, 17.5f), color, 4.5f * unit, 0, thickness);
      draw->AddLine(at(10.f, 5.5f), at(10.f, 8.5f), color, thickness);
      return;
    case Icon::kPulse: {
      const ImVec2 line[] = {at(2.f, 10.f), at(6.f, 10.f), at(8.f, 6.f), at(11.f, 14.f), at(13.f, 10.f), at(18.f, 10.f)};
      draw->AddPolyline(line, 6, color, ImDrawFlags_None, thickness);
      return;
    }
    case Icon::kNr: {
      const ImVec2 n[] = {at(2.5f, 15.f), at(2.5f, 5.f), at(8.f, 15.f), at(8.f, 5.f)};
      draw->AddPolyline(n, 4, color, ImDrawFlags_None, thickness);
      // R: the stem, the bowl and the leg.
      draw->PathLineTo(at(11.f, 15.f));
      draw->PathLineTo(at(11.f, 5.f));
      draw->PathLineTo(at(14.3f, 5.f));
      draw->PathArcTo(at(14.3f, 7.75f), 2.75f * unit, -1.5707963f, 1.5707963f, 10);
      draw->PathLineTo(at(11.f, 10.5f));
      draw->PathStroke(color, ImDrawFlags_None, thickness);
      draw->AddLine(at(14.2f, 10.5f), at(17.5f, 15.f), color, thickness);
      return;
    }
  }
}

inline bool SidebarItem(const SidebarPage& item, bool selected, float width) {
  using ui::Px;
  // The design's: 10 px above and below, a 20 px icon, 6 px, an 11 px label; 10 px corners.
  const ImVec2 size(width, Px(10.f) + Px(20.f) + Px(6.f) + Px(13.f) + Px(10.f));
  const float icon_px = Px(20.f), icon_top = Px(10.f);
  ImGui::PushID(static_cast<int>(item.page));
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const bool pressed = ImGui::InvisibleButton("##page", size);
  const bool hovered = ImGui::IsItemHovered();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float rounding = Px(10.f);
  if (selected || hovered)
    draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y),
                        ImGui::GetColorU32(selected ? ImVec4(.173f, .365f, .62f, .32f) : ImVec4(1.f, 1.f, 1.f, .05f)),
                        rounding);
  if (selected)
    draw->AddRect(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(ImVec4(.43f, .59f, .82f, .45f)), rounding);
  const ImVec4 color = selected ? ImVec4(1.f, 1.f, 1.f, 1.f) : ImVec4(.722f, .765f, .824f, 1.f);  // #b8c3d2
  const float font = ImGui::GetFontSize();
  DrawLineIcon(draw, item.icon, ImVec2(at.x + size.x * .5f, at.y + icon_top + icon_px * .5f), icon_px,
               ImGui::GetColorU32(color), ImGui::GetColorU32(ImVec4(.07f, .1f, .16f, 1.f)));
  const char* label = T(item.label);
  // The label at 11 px; one wider than the item is made smaller still rather than cut.
  float size_px = ui::TextPx(11.f);
  const float full = ImGui::CalcTextSize(label).x;  // at the window's font size
  float label_width = full * size_px / font;
  if (label_width > size.x - Px(8.f)) {
    size_px *= (size.x - Px(8.f)) / label_width;
    label_width = full * size_px / font;
  }
  draw->AddText(ImGui::GetFont(), size_px,
                ImVec2(at.x + (size.x - label_width) * .5f, at.y + icon_top + icon_px + Px(6.f) + (ui::TextPx(13.f) - size_px) * .5f),
                ImGui::GetColorU32(color), label);
  ImGui::PopID();
  return pressed;
}

// Text at one of the design's sizes and weights, vertically centered on `center_y`; returns its width.
inline float DrawSizedText(ImDrawList* draw, float x, float center_y, float design_px, ImVec4 color, const char* text,
                           bool semibold = false) {
  ui::Semibold weight(semibold);
  const float px = ui::TextPx(design_px);
  const float width = ImGui::CalcTextSize(text).x * px / ImGui::GetFontSize();
  draw->AddText(ImGui::GetFont(), px, ImVec2(x, center_y - px * .5f), ImGui::GetColorU32(color), text);
  return width;
}
inline float SizedTextWidth(float design_px, const char* text) {
  return ImGui::CalcTextSize(text).x * ui::TextPx(design_px) / ImGui::GetFontSize();
}

// 2.0.0: the panel's size in the footer, always at hand: the usual ones, the chosen one marked. The slider in
// General > floating panel takes any other. Returns its right edge.
inline float FooterScale(float left, float center_y, float right) {
  using ui::Px;
  static constexpr int kScales[]{50, 75, 100, 150, 200};
  const int now = std::clamp(Setting(3), 50, 250);
  char labels[std::size(kScales)][8];
  float widths[std::size(kScales)], total = 0.f;
  for (size_t i = 0; i < std::size(kScales); ++i) {
    std::snprintf(labels[i], sizeof(labels[i]), "%d%%", kScales[i]);
    total += widths[i] = SizedTextWidth(12.f, labels[i]) + Px(12.f);
  }
  if (left + total > right) return left;
  const float height = Px(24.f), top = center_y - height * .5f;
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(ImVec2(left, top), ImVec2(left + total, top + height), ImGui::GetColorU32(ui::Glass(0.f, .28f)), Px(7.f));
  draw->AddRect(ImVec2(left, top), ImVec2(left + total, top + height), ImGui::GetColorU32(ui::Glass(1.f, .12f)), Px(7.f));
  float x = left;
  for (size_t i = 0; i < std::size(kScales); ++i) {
    ImGui::PushID(kScales[i]);
    ImGui::SetCursorScreenPos(ImVec2(x, top));
    const bool pressed = ImGui::InvisibleButton("##window_scale", ImVec2(widths[i], height));
    const bool hovered = ImGui::IsItemHovered(), chosen = kScales[i] == now;
    ui::Tooltip(T(Str::kPanelWindowScale_w10));
    ImGui::PopID();
    const float inset = Px(2.f);
    if (chosen || hovered)
      draw->AddRectFilled(ImVec2(x + inset, top + inset), ImVec2(x + widths[i] - inset, top + height - inset),
                          ImGui::GetColorU32(chosen ? ui::AccentFill() : ui::Glass(1.f, .08f)), Px(5.f));
    DrawSizedText(draw, x + Px(6.f), center_y, 12.f, chosen ? ui::Bright : ui::FloatingMuted, labels[i]);
    if (pressed && !chosen) {
      const bool changed = adv::Changed();  // applies at once
      adv::Store(adv::kPanelWindow[3], std::to_wstring(kScales[i]));
      adv::Changed() = changed;
    }
    x += widths[i];
  }
  return left + total;
}

// The footer's language button: a globe and the language; it opens the list. Returns its right edge.
inline float FooterLanguage(ImVec2 at, float height) {
  using ui::Px;
  const char* name = ui::LanguageName();
  const ImVec2 size(Px(14.f) + Px(6.f) + SizedTextWidth(12.f, name) + Px(8.f), height);
  ImGui::SetCursorScreenPos(ImVec2(at.x - Px(4.f), at.y));
  if (ImGui::InvisibleButton("##window_language", size)) ImGui::OpenPopup("##window_language_list");
  ui::LanguageTooltip();
  const bool hovered = ImGui::IsItemHovered();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  if (hovered) draw->AddRectFilled(ImVec2(at.x - Px(4.f), at.y), ImVec2(at.x - Px(4.f) + size.x, at.y + size.y),
                                   ImGui::GetColorU32(ui::Glass(1.f, .06f)), Px(6.f));
  const ImVec4 text_color(.788f, .827f, .878f, 1.f);  // #c9d3e0
  const ImU32 color = ImGui::GetColorU32(text_color);
  const float r = Px(6.2f), cy = at.y + height * .5f;
  const ImVec2 c(at.x + Px(7.f), cy);
  const float t = (std::max)(1.f, Px(1.4f));
  draw->AddCircle(c, r, color, 24, t);
  draw->AddLine(ImVec2(c.x - r, cy), ImVec2(c.x + r, cy), color, t);
  draw->AddEllipse(c, ImVec2(r * .42f, r), color, 0.f, 20, t);
  DrawSizedText(draw, at.x + Px(14.f) + Px(6.f), cy, 12.f, text_color, name);
  // The list opens above the button, in glass: 30 px rows, the chosen one in the accent with a check.
  ImGui::SetNextWindowPos(ImVec2(at.x - Px(4.f), at.y - Px(6.f)), ImGuiCond_Always, ImVec2(0.f, 1.f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Px(6.f), Px(6.f)));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, Px(2.f)));
  ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Px(12.f));
  ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, ui::BorderWidth());
  ImGui::PushStyleColor(ImGuiCol_Border, ui::Glass(1.f, .16f));
  if (ImGui::BeginPopup("##window_language_list")) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    float row_width = Px(180.f);
    for (const auto& info : mfgunlock::i18n::kInfo) {
      float w = Px(12.f) + SizedTextWidth(13.f, ui::LanguageLabel(info)) + Px(44.f);
      { ui::Semibold weight; w = (std::max)(w, Px(12.f) + SizedTextWidth(13.f, ui::LanguageLabel(info)) + Px(44.f)); }
      row_width = (std::max)(row_width, w);
    }
    const ImVec2 row(row_width, Px(30.f));
    const auto selected = mfgunlock::i18n::Selected();
    for (const auto& info : mfgunlock::i18n::kInfo) {
      ImGui::PushID(info.code);
      const ImVec2 min = ImGui::GetCursorScreenPos(), max(min.x + row.x, min.y + row.y);
      const bool pressed = ImGui::InvisibleButton("##language", row);
      const bool row_hovered = ImGui::IsItemHovered(), chosen = info.language == selected;
      if (chosen) {
        list->AddRectFilled(min, max, ImGui::GetColorU32(ImVec4(.173f, .365f, .62f, .40f)), Px(8.f));
        list->AddRect(min, max, ImGui::GetColorU32(ImVec4(.43f, .59f, .82f, .40f)), Px(8.f), 0, ui::BorderWidth());
      } else if (row_hovered) {
        list->AddRectFilled(min, max, ImGui::GetColorU32(ui::Glass(1.f, .07f)), Px(8.f));
      }
      const float cy = min.y + row.y * .5f;
      const float name_width = DrawSizedText(list, min.x + Px(12.f), cy, 13.f, chosen ? ui::Bright : text_color,
                                             ui::LanguageLabel(info), chosen);
      if (info.machine_translated)
        DrawSizedText(list, min.x + Px(12.f) + name_width + Px(4.f), cy, 12.f, ui::FloatingMuted, "*");
      if (chosen) {
        const ImVec2 points[3] = {ImVec2(max.x - Px(24.f), cy), ImVec2(max.x - Px(20.f), cy + Px(4.f)),
                                  ImVec2(max.x - Px(12.f), cy - Px(4.f))};
        list->AddPolyline(points, 3, ImGui::GetColorU32(ui::Bright), ImDrawFlags_None, (std::max)(1.f, Px(1.8f)));
      }
      if (pressed) {
        ui::ChooseLanguage(info);
        ImGui::CloseCurrentPopup();
      }
      ImGui::PopID();
    }
    ImGui::EndPopup();
  }
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(4);
  return at.x - Px(4.f) + size.x;
}

inline constexpr const char* kWindowName = "MFG Unlock##mfgunlock_window";
inline constexpr ImVec4 kTint(.055f, .078f, .125f, .55f);  // #0e1420 at 55 %

// 1.12.2: a soft drop shadow around a rounded rectangle, in ReShade's ImGui behind every window. Rings
// outside the rectangle only, so the translucent glass is not darkened from below; the lower edge gets a
// longer, clipped fall-off, as from a light above. HDR10 blends in PQ, where the same alpha darkens far
// more, so it is lighter there.
inline void DrawShadow(ImDrawList* draw, ImVec2 min, ImVec2 max, float rounding) {
  using ui::Px;
  constexpr int kRings = 12;
  const bool pq = g_present_space.load(std::memory_order_relaxed) ==
                  static_cast<int>(reshade::api::color_space::hdr10_st2084);
  const float peak = pq ? .16f : .30f;
  const auto rings = [&](float spread, float drop) {
    const float step = spread / static_cast<float>(kRings);
    for (int k = 0; k < kRings; ++k) {
      const float grow = (static_cast<float>(k) + .5f) * step, t = 1.f - static_cast<float>(k) / kRings;
      draw->AddRect(ImVec2(min.x - grow, min.y - grow + drop), ImVec2(max.x + grow, max.y + grow + drop),
                    ImGui::GetColorU32(ImVec4(0.f, 0.f, 0.f, peak * t * t / 2.f)), rounding + grow, 0, step + .5f);
    }
  };
  rings(Px(22.f), 0.f);  // all around
  draw->PushClipRect(ImVec2(min.x - Px(40.f), max.y), ImVec2(max.x + Px(40.f), max.y + Px(48.f)), false);
  rings(Px(30.f), Px(8.f));  // below
  draw->PopClipRect();
}
// Set while DrawWindow runs in the Direct2D renderer's ImGui: the shadow is drawn in ReShade's instead.
inline bool g_in_renderer = false;

// The window, in whichever ImGui is current: ReShade's, or the Direct2D renderer's (dwui), whose image is
// shown over the blur. `backdrop` is the blur to draw inside the window (ReShade's ImGui only); `blurred`
// says whether one is under it, so the glass keeps the design's 55 % tint, or 64 % over the bare game.
// Returns false when it was closed.
inline bool DrawWindow(reshade::api::effect_runtime* runtime, reshade::api::resource_view backdrop, bool blurred) {
  using ui::Px;
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  if (g_first_frame) {
    g_first_frame = false;
    const ImVec2 size((std::min)(Px(720.f), display.x * .9f), (std::min)(Px(760.f), display.y * .88f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(display.x * .5f, display.y * .5f), ImGuiCond_Always, ImVec2(.5f, .5f));
  }
  // 2.0.0: another panel size: the window grows or shrinks with its text, about its center and inside the screen.
  static float em = 0.f;
  static ImVec2 last_pos, last_size;
  if (em > 0.f && em != ui::FloatingEm() && last_size.x > 0.f) {
    const float ratio = ui::FloatingEm() / em;
    const ImVec2 size((std::min)(last_size.x * ratio, display.x * .96f), (std::min)(last_size.y * ratio, display.y * .94f));
    const ImVec2 pos(std::clamp(last_pos.x + (last_size.x - size.x) * .5f, 0.f, display.x - size.x),
                     std::clamp(last_pos.y + (last_size.y - size.y) * .5f, 0.f, display.y - size.y));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
  }
  em = ui::FloatingEm();
  ImGui::SetNextWindowSizeConstraints(ImVec2(Px(480.f), Px(360.f)), ImVec2(FLT_MAX, FLT_MAX));
  ui::FloatingStyle() = true;
  // Glass: the blurred game under the tint, a light rim, and a soft sheen at the top.
  const float rounding = Px(18.f);
  const ImVec4 bg = backdrop != 0 ? ImVec4(0, 0, 0, 0) : ImVec4(kTint.x, kTint.y, kTint.z, blurred ? kTint.w : .64f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, bg);
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.f, 1.f, 1.f, .24f));
  // An overlay scroll bar, as in the design: no track, a thin rounded light thumb.
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ui::Glass(1.f, .16f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ui::Glass(1.f, .26f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ui::Glass(1.f, .34f));
  // Drop-down lists and tooltips open in their own windows, outside the blur: the tint, nearly opaque.
  ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(kTint.x, kTint.y, kTint.z, .94f));
  // The resize grip in the corner: invisible until hovered.
  ImGui::PushStyleColor(ImGuiCol_ResizeGrip, ImVec4(0, 0, 0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rounding);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, (std::max)(2.f, Px(2.4f)));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, (std::max)(6.f, Px(6.f)));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, Px(6.f));
  ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Px(10.f));
  bool open = true;
  constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
  if (ImGui::Begin(kWindowName, &open, kFlags)) {
    const ImVec2 min = ImGui::GetWindowPos(), max(min.x + ImGui::GetWindowWidth(), min.y + ImGui::GetWindowHeight());
    const float width = max.x - min.x, height = max.y - min.y;
    last_pos = min;
    last_size = ImVec2(width, height);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (!g_in_renderer) DrawShadow(ImGui::GetBackgroundDrawList(), min, max, rounding);
    if (backdrop != 0) {
      DrawBackdrop(draw, backdrop, min, max, rounding);
      draw->AddRectFilled(min, max, ImGui::GetColorU32(kTint), rounding);
    }
    // The sheen: white fading out over the top 240 px, in four steps.
    for (int i = 0; i < 4; ++i) {
      const float top = min.y + Px(60.f) * static_cast<float>(i);
      draw->AddRectFilled(ImVec2(min.x, top), ImVec2(max.x, top + Px(60.f)),
                          ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, .018f * static_cast<float>(4 - i) / 4.f)),
                          i == 0 ? rounding : 0.f, i == 0 ? ImDrawFlags_RoundCornersTop : ImDrawFlags_RoundCornersNone);
    }

    // Header, 58 px: the name (15 px semibold) and version (13 px), the shortcut chip and the close button.
    const float header = Px(58.f), footer = Px(40.f), sidebar = Px(96.f);
    {
      const float mid = min.y + header * .5f;
      float x = min.x + Px(20.f);
      x += DrawSizedText(draw, x, mid, 15.f, ui::Bright, ui::kName, true) + Px(10.f);
      DrawSizedText(draw, x, mid, 13.f, ui::FloatingMuted, ui::kVersion);
      // Close: a 32 px square with a drawn x, 16 px from the edge.
      const ImVec2 close_at(max.x - Px(16.f) - Px(32.f), mid - Px(16.f));
      ImGui::SetCursorScreenPos(close_at);
      if (ImGui::InvisibleButton("##close", ImVec2(Px(32.f), Px(32.f)))) open = false;
      const bool hovered = ImGui::IsItemHovered();
      ui::Tooltip(T(Str::kPanelWindowClose_w7));
      if (hovered)
        draw->AddRectFilled(close_at, ImVec2(close_at.x + Px(32.f), close_at.y + Px(32.f)),
                            ImGui::GetColorU32(ui::Glass(1.f, .08f)), Px(8.f));
      const ImVec2 c(close_at.x + Px(16.f), mid);
      const ImU32 xc = ImGui::GetColorU32(ImVec4(.788f, .827f, .878f, 1.f));
      const float arm = Px(4.f), t = (std::max)(1.f, Px(1.8f));
      draw->AddLine(ImVec2(c.x - arm, c.y - arm), ImVec2(c.x + arm, c.y + arm), xc, t);
      draw->AddLine(ImVec2(c.x + arm, c.y - arm), ImVec2(c.x - arm, c.y + arm), xc, t);
      // The shortcut: a 12 px chip, 4 x 8 px padding, 6 px corners, 10 px before the close button.
      const std::string shortcut = ShortcutName();
      if (!shortcut.empty()) {
        const ImVec2 chip(SizedTextWidth(12.f, shortcut.c_str()) + Px(16.f), Px(12.f) * 1.25f + Px(8.f));
        const ImVec2 at(close_at.x - Px(10.f) - chip.x, mid - chip.y * .5f);
        draw->AddRectFilled(at, ImVec2(at.x + chip.x, at.y + chip.y), ImGui::GetColorU32(ui::Glass(1.f, .08f)), Px(6.f));
        draw->AddRect(at, ImVec2(at.x + chip.x, at.y + chip.y), ImGui::GetColorU32(ui::Glass(1.f, .12f)), Px(6.f));
        DrawSizedText(draw, at.x + Px(8.f), mid, 12.f, ImVec4(.788f, .827f, .878f, 1.f), shortcut.c_str());
      }
      draw->AddLine(ImVec2(min.x, min.y + header), ImVec2(max.x, min.y + header), ImGui::GetColorU32(ui::Glass(1.f, .10f)));
    }

    const float body = (std::max)(1.f, height - header - footer);
    // Sidebar, 96 px: 12 px above, 10 px at the sides, 6 px between items; a line at its right.
    ImGui::SetCursorScreenPos(ImVec2(min.x, min.y + header));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Px(10.f), Px(12.f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, Px(6.f)));
    if (ImGui::BeginChild("##mfgunlock_sidebar", ImVec2(sidebar, body), ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
      for (const auto& item : kPages) {
        const bool selected = g_window_nav.page == item.page ||
                              (item.page == UiPage::Support && g_window_nav.page == UiPage::DlssInfo);
        if (SidebarItem(item, selected, sidebar - Px(20.f))) {
          g_window_nav.page = item.page == UiPage::Support && g_window_nav.runtime_info ? UiPage::DlssInfo : item.page;
        }
      }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    draw->AddLine(ImVec2(min.x + sidebar, min.y + header), ImVec2(min.x + sidebar, min.y + header + body),
                  ImGui::GetColorU32(ui::Glass(1.f, .08f)));
    // The page: 14 px above, 18 px at the sides.
    ImGui::SetCursorScreenPos(ImVec2(min.x + sidebar + 1.f, min.y + header));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Px(18.f), Px(14.f)));
    if (ImGui::BeginChild("##mfgunlock_page", ImVec2(width - sidebar - 1.f, body), ImGuiChildFlags_AlwaysUseWindowPadding))
      DrawPanel(runtime, true);
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    // Footer, 40 px: the language and the panel's size at the left; the keys at the right, 12 px, where they fit
    // (2.0.0: the header already has the name and the version).
    {
      const float top = max.y - footer;
      draw->AddLine(ImVec2(min.x, top), ImVec2(max.x, top), ImGui::GetColorU32(ui::Glass(1.f, .10f)));
      const float language = FooterLanguage(ImVec2(min.x + Px(18.f), top + Px(8.f)), footer - Px(16.f));
      const float used = FooterScale(language + Px(12.f), top + footer * .5f, max.x - Px(18.f)) + Px(12.f);
      std::string keys;
      const std::string shortcut = ShortcutName();
      char part[256];
      if (!shortcut.empty()) {
        std::snprintf(part, sizeof(part), T(Str::kPanelWindowFooterToggle_w9), shortcut.c_str());
        keys = std::string(part) + " \xc2\xb7 ";
      }
      keys += T(Str::kPanelWindowFooterEsc_w10);
      if (used + SizedTextWidth(12.f, keys.c_str()) > max.x - Px(18.f)) keys = T(Str::kPanelWindowFooterEsc_w10);
      const float keys_x = max.x - Px(18.f) - SizedTextWidth(12.f, keys.c_str());
      if (keys_x >= used) DrawSizedText(draw, keys_x, top + footer * .5f, 12.f, ui::FloatingMuted, keys.c_str());
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(6);
  ImGui::PopStyleColor(8);
  ui::FloatingStyle() = false;
  return open;
}

// ---- The start-up notice ----
// When the game starts, a glass card at the top right names the mod and the window's shortcut for a
// few seconds, then fades. The overlay event is registered for it and given back afterwards (OnPresent),
// so ReShade builds no ImGui frame for us once it is gone, as before. Opening the window ends it.
inline std::atomic_int g_toast{0};  // 0 none, 1 showing, 2 finished
inline std::chrono::steady_clock::time_point g_toast_start{};
inline bool g_toast_started = false;
inline constexpr float kToastIn = .35f, kToastHold = 7.f, kToastOut = .6f;

// Its opacity now; 0 once it is over.
inline float g_toast_remaining = 1.f;  // of its time, 1 to 0 (the line along its bottom)
inline float ToastAlpha() {
  if (g_toast.load(std::memory_order_relaxed) != 1) return 0.f;
  const auto now = std::chrono::steady_clock::now();
  if (!g_toast_started) {
    g_toast_started = true;
    g_toast_start = now;
  }
  const float t = std::chrono::duration<float>(now - g_toast_start).count();
  if (t >= kToastIn + kToastHold + kToastOut) {
    g_toast.store(2, std::memory_order_relaxed);
    return 0.f;
  }
  g_toast_remaining = 1.f - t / (kToastIn + kToastHold + kToastOut);
  float a = t < kToastIn ? t / kToastIn : t > kToastIn + kToastHold ? 1.f - (t - kToastIn - kToastHold) / kToastOut : 1.f;
  a = (std::clamp)(a, 0.f, 1.f);
  return a * a * (3.f - 2.f * a);  // smoothstep
}

inline constexpr const char* kToastName = "##mfgunlock_toast";

// The card, in whichever ImGui is current. `alpha` fades it; `remaining` (1 to 0) is the time left, a thin
// accent line along the bottom. The icon at the left (stacked frames, the mod's subject); the name in
// semibold with the version; the shortcut as a key cap and what it does.
inline void DrawToast(float alpha, float remaining, bool blurred) {
  using ui::Px;
  const std::string shortcut = ShortcutName();
  if (shortcut.empty()) return;
  ui::FloatingStyle() = true;
  const char* opens = T(Str::kPanelWindowToastOpens_w11);
  const float title_w = [&] { ui::Semibold w; return SizedTextWidth(14.f, ui::kName); }();
  const float line1 = title_w + Px(8.f) + SizedTextWidth(12.f, ui::kVersion);
  const float key_w = [&] { ui::Semibold w; return SizedTextWidth(12.f, shortcut.c_str()); }();
  const ImVec2 key(key_w + Px(14.f), Px(22.f));
  const float line2 = key.x + Px(8.f) + SizedTextWidth(12.f, opens);
  const float pad = Px(16.f), tile = Px(42.f), gap = Px(14.f);
  const ImVec2 size(pad + tile + gap + (std::max)(line1, line2) + Px(20.f), pad + tile + pad + Px(4.f));
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  // At the top right (Steam's own notices take the bottom right); it slides in from the right as it appears.
  const ImVec2 at(display.x - Px(24.f) - size.x + Px(16.f) * (1.f - alpha), Px(24.f));
  ImGui::SetNextWindowPos(at, ImGuiCond_Always);
  ImGui::SetNextWindowSize(size, ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs |
                                      ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings |
                                      ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoMove;
  if (ImGui::Begin(kToastName, nullptr, kFlags)) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 max(at.x + size.x, at.y + size.y);
    const float rounding = Px(8.f);  // a little rounded: the window's 18 px stay its own
    // Glass: the tint over the blur (drawn under it by the caller), a sheen at the top, the rim.
    // Over the blur, the window's 55 % tint; over the bare game, denser so the text stays readable.
    draw->AddRectFilled(at, max, ImGui::GetColorU32(ImVec4(kTint.x, kTint.y, kTint.z, blurred ? kTint.w : .80f)), rounding);
    for (int i = 0; i < 3; ++i) {  // the sheen, fading over the top half in three steps
      const float top = at.y + size.y * .5f * static_cast<float>(i) / 3.f;
      draw->AddRectFilled(ImVec2(at.x, top), ImVec2(max.x, top + size.y * .5f / 3.f),
                          ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, .016f * static_cast<float>(3 - i))), i == 0 ? rounding : 0.f,
                          i == 0 ? ImDrawFlags_RoundCornersTop : ImDrawFlags_RoundCornersNone);
    }
    draw->AddRect(at, max, ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, .22f)), rounding, 0, (std::max)(1.5f, Px(1.5f)));
    // The icon, on the glass: three stacked frames (34 px, a 24-unit drawing), the front one in the accent.
    const ImVec2 t0(at.x + pad, at.y + pad), t1(t0.x + tile, t0.y + tile);
    {
      const float u = Px(34.f) / 24.f;
      const ImVec2 o(t0.x + tile * .5f - 12.f * u, t0.y + tile * .5f - 12.f * u);
      const float th = (std::max)(1.f, 1.5f * u);
      const float xs[3] = {9.f, 6.f, 3.f}, ys[3] = {3.5f, 6.5f, 9.5f}, alphas[3] = {.35f, .65f, 1.f};
      for (int i = 0; i < 3; ++i) {
        const ImVec2 a(o.x + xs[i] * u, o.y + ys[i] * u), b(a.x + 12.f * u, a.y + 9.f * u);
        if (i == 2) draw->AddRectFilled(a, b, ImGui::GetColorU32(ImVec4(.173f, .365f, .62f, 1.f)));
        draw->AddRect(a, b, ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, alphas[i])), 0.f, 0, th);
      }
    }
    // The text: two rows centered on the icon.
    const float x = t1.x + gap;
    const float y1 = t0.y + Px(9.f), y2 = t1.y - key.y * .5f + Px(1.f);
    const float w = DrawSizedText(draw, x, y1, 14.f, ui::Bright, ui::kName, true);
    DrawSizedText(draw, x + w + Px(8.f), y1, 12.f, ui::FloatingMuted, ui::kVersion);
    const ImVec2 k0(x, y2 - key.y * .5f), k1(x + key.x, y2 + key.y * .5f);
    draw->AddRectFilled(k0, k1, ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, .10f)), Px(4.f));
    draw->AddRectFilled(ImVec2(k0.x, k1.y - Px(2.f)), k1, ImGui::GetColorU32(ImVec4(0.f, 0.f, 0.f, .18f)), Px(4.f),
                        ImDrawFlags_RoundCornersBottom);
    draw->AddRect(k0, k1, ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, .22f)), Px(4.f), 0, (std::max)(1.f, Px(1.f)));
    DrawSizedText(draw, x + Px(7.f), y2 - Px(.5f), 12.f, ui::Bright, shortcut.c_str(), true);
    DrawSizedText(draw, x + key.x + Px(8.f), y2, 12.f, ImVec4(.788f, .827f, .878f, 1.f), opens);
    // Time left: a thin accent line along the bottom edge, inside the rim.
    const float inset = rounding * .6f, bar = (std::max)(1.5f, Px(2.f));  // clear of the rounded corners
    const float len = (size.x - inset * 2.f) * (std::clamp)(remaining, 0.f, 1.f);
    if (len > 1.f)
      draw->AddRectFilled(ImVec2(at.x + inset, max.y - Px(1.5f) - bar), ImVec2(at.x + inset + len, max.y - Px(1.5f)),
                          ImGui::GetColorU32(ImVec4(.36f, .58f, .95f, .55f)));
  }
  ImGui::End();
  ImGui::PopStyleVar(3);
  ui::FloatingStyle() = false;
}

#ifdef MFGUNLOCK_DWUI
// ---- The Direct2D + DirectWrite renderer (dwui/) ----
// Each frame the window is built in the renderer's own ImGui (ReShade's function table pointed at it
// meanwhile, so every page draws there unchanged), recorded, and drawn by Direct2D on the CPU into an
// image, only when something changed; the image is uploaded to a texture of the game's device and shown,
// over the blur, by a borderless window of ReShade's ImGui. Should the renderer not start (no DirectWrite),
// the window is drawn by ReShade's ImGui as before.
namespace dw = mfgunlock::dwui;

inline int g_dw_state = 0;  // 0 not tried, 1 ready, -1 failed
inline bool DwReady() {
  if (g_dw_state == 0) {
    g_dw_state = dw::Init() ? 1 : -1;
    reshade::log::message(g_dw_state > 0 ? reshade::log::level::info : reshade::log::level::warning,
                          g_dw_state > 0 ? "mfgunlock: floating panel drawn with Direct2D + DirectWrite."
                                         : "mfgunlock: DirectWrite unavailable; floating panel drawn with ReShade's ImGui.");
  }
  return g_dw_state > 0;
}

// The image on the game's device, and the ring of upload buffers that fill it (D3D12, Vulkan).
struct PanelImage {
  reshade::api::effect_runtime* runtime = nullptr;
  reshade::api::resource texture{};
  reshade::api::resource_view view{};
  uint32_t width = 0, height = 0;  // the texture's (grown in steps, never shrunk while open)
  static constexpr int kRing = 3;
  reshade::api::resource upload[kRing]{};
  uint64_t upload_size = 0;
  int next = 0;
  uint64_t hash = 0;
  int x = 0, y = 0, w = 0, h = 0;  // the image: where on screen, and its size inside the texture
  bool valid = false;
  std::vector<uint8_t> pixels;
  // HDR: the image over the blur, composed for ReShade's HDR ImGui (panel_backdrop.hlsl, `compose`).
  reshade::api::resource composed{};
  reshade::api::resource_view composed_srv{}, composed_uav{};
  uint32_t composed_width = 0, composed_height = 0;
};
inline PanelImage g_image;

inline void FreePanelImage(bool wait_for_gpu) {
  PanelImage& img = g_image;
  if (img.runtime != nullptr) {
    reshade::api::device* const device = img.runtime->get_device();
    if (wait_for_gpu && (img.texture != 0 || img.upload[0] != 0)) img.runtime->get_command_queue()->wait_idle();
    if (img.view != 0) device->destroy_resource_view(img.view);
    if (img.texture != 0) device->destroy_resource(img.texture);
    if (img.composed_srv != 0) device->destroy_resource_view(img.composed_srv);
    if (img.composed_uav != 0) device->destroy_resource_view(img.composed_uav);
    if (img.composed != 0) device->destroy_resource(img.composed);
    for (auto& buffer : img.upload)
      if (buffer != 0) device->destroy_resource(buffer);
  }
  img = {};
}

inline bool UploadPanelImage(reshade::api::effect_runtime* runtime, const dw::Frame& frame) {
  using namespace reshade::api;
  PanelImage& img = g_image;
  const int x0 = static_cast<int>(frame.bounds[0]), y0 = static_cast<int>(frame.bounds[1]);
  const int w = static_cast<int>(frame.bounds[2]) - x0, h = static_cast<int>(frame.bounds[3]) - y0;
  if (w <= 0 || h <= 0) {
    img.valid = false;
    return false;
  }
  if (img.runtime == runtime && img.valid && img.hash == frame.hash) return true;  // unchanged: nothing to do
  if (img.runtime != runtime) FreePanelImage(img.runtime != nullptr);
  device* const dev = runtime->get_device();
  // The texture: grown to the next multiple of 256, so moving or resizing rarely recreates it.
  const uint32_t need_w = (static_cast<uint32_t>(w) + 255u) & ~255u, need_h = (static_cast<uint32_t>(h) + 255u) & ~255u;
  if (img.texture == 0 || need_w > img.width || need_h > img.height) {
    const uint32_t tw = (std::max)(need_w, img.width), th = (std::max)(need_h, img.height);
    FreePanelImage(img.texture != 0);
    img.runtime = runtime;
    if (!dev->create_resource(resource_desc(tw, th, 1, 1, format::b8g8r8a8_unorm, 1, memory_heap::gpu_only,
                                            resource_usage::shader_resource | resource_usage::copy_dest),
                              nullptr, resource_usage::shader_resource, &img.texture) ||
        !dev->create_resource_view(img.texture, resource_usage::shader_resource,
                                   resource_view_desc(format::b8g8r8a8_unorm), &img.view)) {
      FreePanelImage(false);
      return false;
    }
    img.width = tw;
    img.height = th;
  }
  img.runtime = runtime;
  if (!dw::Render(frame, x0, y0, w, h, img.pixels)) return false;
  const device_api api = dev->get_api();
  const subresource_box box{0, 0, 0, static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
  if (api == device_api::d3d10 || api == device_api::d3d11) {
    // Their update_texture_region is a plain UpdateSubresource.
    dev->update_texture_region(subresource_data{img.pixels.data(), static_cast<uint32_t>(w) * 4u, 0u}, img.texture, 0, &box);
  } else {
    // D3D12 and Vulkan: their update_texture_region waits for the GPU; a ring of upload buffers instead,
    // copied on the runtime's command list ahead of ImGui's drawing. Rows padded to 256 bytes (D3D12).
    const uint32_t pitch = (static_cast<uint32_t>(w) * 4u + 255u) & ~255u;
    const uint64_t size = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(h);
    if (size > img.upload_size) {
      if (img.upload[0] != 0) runtime->get_command_queue()->wait_idle();
      for (auto& buffer : img.upload) {
        if (buffer != 0) dev->destroy_resource(buffer);
        buffer = {};
      }
      const uint64_t alloc = (size + 0xFFFFFull) & ~0xFFFFFull;  // whole MiB
      for (auto& buffer : img.upload) {
        if (!dev->create_resource(resource_desc(alloc, memory_heap::cpu_to_gpu, resource_usage::copy_source), nullptr,
                                  resource_usage::cpu_access, &buffer)) {
          FreePanelImage(true);
          return false;
        }
      }
      img.upload_size = alloc;
    }
    const resource buffer = img.upload[img.next];
    img.next = (img.next + 1) % PanelImage::kRing;
    void* mapped = nullptr;
    if (!dev->map_buffer_region(buffer, 0, UINT64_MAX, map_access::write_only, &mapped) || mapped == nullptr) return false;
    for (int row = 0; row < h; ++row)
      std::memcpy(static_cast<uint8_t*>(mapped) + static_cast<size_t>(row) * pitch,
                  img.pixels.data() + static_cast<size_t>(row) * static_cast<size_t>(w) * 4u, static_cast<size_t>(w) * 4u);
    dev->unmap_buffer_region(buffer);
    command_list* const cmd = runtime->get_command_queue()->get_immediate_command_list();
    cmd->barrier(img.texture, resource_usage::shader_resource, resource_usage::copy_dest);
    cmd->copy_buffer_to_texture(buffer, 0, pitch / 4u, static_cast<uint32_t>(h), img.texture, 0, &box);
    cmd->barrier(img.texture, resource_usage::copy_dest, resource_usage::shader_resource);
  }
  img.x = x0;
  img.y = y0;
  img.w = w;
  img.h = h;
  img.hash = frame.hash;
  img.valid = true;
  return true;
}

// HDR: the panel's image over the blur in one RGBA16F texture, which ImGui draws as it is; 0 where it
// can't (SDR, no blur, no pass): the blur and the image are then drawn apart, as before.
inline reshade::api::resource_view ComposeHdr(reshade::api::effect_runtime* runtime, const float* panel,
                                              const float* card) {
  using namespace reshade::api;
  PanelImage& img = g_image;
  const Backdrop& b = g_backdrop;
  const HdrPass& pass = g_hdr_pass;
  if (b.mode <= 0 || b.runtime != runtime || b.all_levels == 0 || pass.compose_failed || !img.valid ||
      img.runtime != runtime)
    return {};
  device* const dev = runtime->get_device();
  if (img.composed == 0 || img.composed_width != img.width || img.composed_height != img.height) {
    if (img.composed != 0) {
      runtime->get_command_queue()->wait_idle();
      dev->destroy_resource_view(img.composed_srv);
      dev->destroy_resource_view(img.composed_uav);
      dev->destroy_resource(img.composed);
      img.composed = {};
      img.composed_srv = img.composed_uav = {};
    }
    constexpr format kFloat = format::r16g16b16a16_float;
    if (!dev->create_resource(resource_desc(img.width, img.height, 1, 1, kFloat, 1, memory_heap::gpu_only,
                                            resource_usage::shader_resource | resource_usage::unordered_access),
                              nullptr, resource_usage::shader_resource, &img.composed) ||
        !dev->create_resource_view(img.composed, resource_usage::shader_resource, resource_view_desc(kFloat), &img.composed_srv) ||
        !dev->create_resource_view(img.composed, resource_usage::unordered_access, resource_view_desc(kFloat), &img.composed_uav)) {
      if (img.composed_srv != 0) dev->destroy_resource_view(img.composed_srv);
      if (img.composed_uav != 0) dev->destroy_resource_view(img.composed_uav);
      if (img.composed != 0) dev->destroy_resource(img.composed);
      img.composed = {};
      img.composed_srv = img.composed_uav = {};
      g_hdr_pass.compose_failed = true;
      reshade::log::message(reshade::log::level::warning, "mfgunlock: floating panel: no HDR composition (texture).");
      return {};
    }
    img.composed_width = img.width;
    img.composed_height = img.height;
    reshade::log::message(reshade::log::level::info, "mfgunlock: floating panel composed for HDR.");
  }
  float constants[20] = {};
  const uint32_t mode = static_cast<uint32_t>(b.mode);
  std::memcpy(&constants[0], &mode, sizeof(mode));
  constants[1] = OverlayWhite(runtime);
  constants[2] = static_cast<float>(img.x);
  constants[3] = static_cast<float>(img.y);
  constants[4] = static_cast<float>(img.w);
  constants[5] = static_cast<float>(img.h);
  constants[6] = static_cast<float>(b.width);
  constants[7] = static_cast<float>(b.height);
  if (panel != nullptr) std::memcpy(&constants[8], panel, 4 * sizeof(float));
  constants[12] = ui::Px(18.f);
  constants[13] = ui::Px(8.f);
  constants[14] = panel != nullptr ? 1.f : 0.f;
  constants[15] = card != nullptr ? 1.f : 0.f;
  if (card != nullptr) std::memcpy(&constants[16], card, 4 * sizeof(float));
  command_list* const cmd = runtime->get_command_queue()->get_immediate_command_list();
  cmd->barrier(img.composed, resource_usage::shader_resource, resource_usage::unordered_access);
  cmd->bind_pipeline(pipeline_stage::all_compute, pass.compose);
  cmd->push_descriptors(shader_stage::all_compute, pass.compose_layout, 0,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::shader_resource_view, &b.all_levels});
  cmd->push_descriptors(shader_stage::all_compute, pass.compose_layout, 1,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::shader_resource_view, &img.view});
  cmd->push_descriptors(shader_stage::all_compute, pass.compose_layout, 2,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::unordered_access_view, &img.composed_uav});
  cmd->push_constants(shader_stage::all_compute, pass.compose_layout, 3, 0, 20, constants);
  cmd->dispatch((static_cast<uint32_t>(img.w) + 7) / 8, (static_cast<uint32_t>(img.h) + 7) / 8, 1);
  if (dev->get_api() == device_api::d3d11) {  // free the UAV slot before ImGui reads it
    const resource_view none{};
    cmd->push_descriptors(shader_stage::all_compute, pass.compose_layout, 2,
                          descriptor_table_update{{}, 0, 0, 1, descriptor_type::unordered_access_view, &none});
  }
  cmd->barrier(img.composed, resource_usage::unordered_access, resource_usage::shader_resource);
  return img.composed_srv;
}

// ReShade's function table pointed at the renderer's ImGui for a scope, and back however it ends.
struct TableSwap {
  const imgui_function_table* saved;
  explicit TableSwap(const void* table) : saved(imgui_function_table_instance()) {
    imgui_function_table_instance() = static_cast<const imgui_function_table*>(table);
  }
  ~TableSwap() { imgui_function_table_instance() = saved; }
  TableSwap(const TableSwap&) = delete;
  TableSwap& operator=(const TableSwap&) = delete;
};

inline const wchar_t* LocaleFor(mfgunlock::i18n::Language language) {
  switch (language) {
    case mfgunlock::i18n::Language::kPortugueseBrazil: return L"pt-BR";
    case mfgunlock::i18n::Language::kSpanish: return L"es-ES";
    case mfgunlock::i18n::Language::kJapanese: return L"ja-JP";
    case mfgunlock::i18n::Language::kKorean: return L"ko-KR";
    case mfgunlock::i18n::Language::kChineseSimplified: return L"zh-CN";
    case mfgunlock::i18n::Language::kRussian: return L"ru-RU";
    case mfgunlock::i18n::Language::kUkrainian: return L"uk-UA";
    case mfgunlock::i18n::Language::kFrench: return L"fr-FR";
    default: return L"en-US";
  }
}

// Returns false when the window was closed.
inline bool DrawWithRenderer(reshade::api::effect_runtime* runtime, bool window, reshade::api::resource_view backdrop,
                             float scale, float toast) {
  // ReShade's input, for the renderer's ImGui (ReShade blocks it from the game meanwhile).
  const ImGuiIO& io = ImGui::GetIO();
  dw::Input input;
  input.display[0] = io.DisplaySize.x;
  input.display[1] = io.DisplaySize.y;
  input.delta_time = io.DeltaTime;
  input.mouse[0] = io.MousePos.x;
  input.mouse[1] = io.MousePos.y;
  for (int i = 0; i < 5; ++i) input.mouse_down[i] = io.MouseDown[i];
  input.wheel = io.MouseWheel;
  input.wheel_h = io.MouseWheelH;
  input.ctrl = io.KeyCtrl;
  input.shift = io.KeyShift;
  input.alt = io.KeyAlt;
  input.super = io.KeySuper;
  for (int i = 0; i < ImGuiKey_NamedKey_COUNT && i < dw::Input::kKeyCount; ++i) input.keys[i] = io.KeysData[i].Down;
  for (const ImWchar c : io.InputQueueCharacters) input.characters.push_back(c);

  dw::fonts::SetLocale(LocaleFor(mfgunlock::i18n::Effective()));
  const float em = 13.f * scale;  // the design's body text, CSS pixels
  const float font_px = dw::LineHeightForEm(em);
  bool open = true;
  dw::BeginFrame(input, font_px);
  {
    TableSwap swap(dw::FunctionTable());
    ui::FloatingEm() = scale;
    ui::FloatingBase() = font_px;
    ui::FloatingLineScale() = font_px / em;
    ui::FloatingSemibold() = dw::SemiboldFont();
    g_in_renderer = true;
    if (window) open = DrawWindow(runtime, {}, backdrop != 0);
    if (toast > 0.f) DrawToast(toast, g_toast_remaining, backdrop != 0);
    g_in_renderer = false;
    ui::FloatingSemibold() = nullptr;
    ui::FloatingLineScale() = 1.f;
  }
  const dw::Frame& frame = dw::EndFrame();
  if (!UploadPanelImage(runtime, frame) || !g_image.valid) return open;

  // In ReShade's ImGui: a borderless window over the image's area, the blur under the panel, the image.
  const PanelImage& img = g_image;
  float panel[4]{};
  const bool has_panel = window && dw::WindowRect(kWindowName, panel);
  if (has_panel)  // behind every window of ReShade's ImGui, so outside the panel's image as well
    DrawShadow(ImGui::GetBackgroundDrawList(), ImVec2(panel[0], panel[1]), ImVec2(panel[2], panel[3]), ui::Px(18.f));
  ImGui::SetNextWindowPos(ImVec2(static_cast<float>(img.x), static_cast<float>(img.y)), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(static_cast<float>(img.w), static_cast<float>(img.h)), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  constexpr ImGuiWindowFlags kHost = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollWithMouse |
                                     ImGuiWindowFlags_NoInputs;  // the panel's input goes to the renderer's ImGui
  if (ImGui::Begin("##mfgunlock_window_image", nullptr, kHost)) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    float card[4]{};
    const bool card_shown = toast > 0.f && dw::WindowRect(kToastName, card);
    // HDR: the blur and the image composed in one texture (as SDR blends them).
    const reshade::api::resource_view composed =
        backdrop != 0 ? ComposeHdr(runtime, has_panel ? panel : nullptr, card_shown ? card : nullptr)
                      : reshade::api::resource_view{};
    if (composed == 0 && backdrop != 0 && has_panel)
      DrawBackdrop(draw, backdrop, ImVec2(panel[0], panel[1]), ImVec2(panel[2], panel[3]), ui::Px(18.f));
    if (composed == 0 && backdrop != 0 && card_shown)
      DrawBackdrop(draw, backdrop, ImVec2(card[0], card[1]), ImVec2(card[2], card[3]), ui::Px(8.f));
    static bool logged = false;
    if (card_shown && !logged) {
      logged = true;
      reshade::log::message(reshade::log::level::info, backdrop != 0 ? "mfgunlock: start-up notice shown, with blur."
                                                                     : "mfgunlock: start-up notice shown, without blur.");
    }
    const ImVec2 at(static_cast<float>(img.x), static_cast<float>(img.y));
    draw->AddImage(ImTextureRef(static_cast<ImTextureID>((composed != 0 ? composed : img.view).handle)), at,
                   ImVec2(at.x + static_cast<float>(img.w), at.y + static_cast<float>(img.h)), ImVec2(0.f, 0.f),
                   ImVec2(static_cast<float>(img.w) / static_cast<float>(img.width),
                          static_cast<float>(img.h) / static_cast<float>(img.height)));
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  return open;
}
#endif

inline void OnOverlay(reshade::api::effect_runtime* runtime) {
  if (runtime == nullptr) return;
  const bool window = g_open.load(std::memory_order_relaxed);
  // Closing: the game keeps waiting for its input until the keys and buttons that closed the window (Esc,
  // the shortcut, the close button's click) are up, so it sees neither their press nor their release;
  // a release alone, in a DirectInput game, left its menus and inventory deaf until Alt+Tab. ReShade's
  // own key state is read here: its GetAsyncKeyState hook says "up" while it blocks.
  // Only those keys, and at most for a second: a key whose release ReShade missed (Alt+Tab, a release
  // it dropped while blocking) would otherwise keep the game's input blocked for good.
  static bool was_open = false;
  static ULONGLONG holding_since = 0;
  if (was_open && !window) holding_since = GetTickCount64();
  was_open = window;
  if (holding_since != 0) {
    const int modifiers[] = {0, VK_SHIFT, VK_CONTROL, VK_MENU};
    const uint32_t keys[] = {VK_ESCAPE, VK_LBUTTON, static_cast<uint32_t>(std::clamp(Setting(1), 0, 254)),
                             static_cast<uint32_t>(modifiers[std::clamp(Setting(2), 0, 3)])};
    bool held = false;
    for (const uint32_t key : keys) held = held || (key != 0 && runtime->is_key_down(key));
    if (held && GetTickCount64() - holding_since < 1000) runtime->block_input_next_frame();
    else holding_since = 0;
  }
  // Opening the window ends the notice; the event then stays registered, as for the window alone.
  if (window && g_toast.load(std::memory_order_relaxed) == 1) g_toast.store(0, std::memory_order_relaxed);
  const float toast = window ? 0.f : ToastAlpha();
  if (!window && toast <= 0.f) {
    if (g_backdrop.texture != 0) FreeBackdrop(true);  // nothing shown: give the copies' memory back
#ifdef MFGUNLOCK_DWUI
    if (g_image.texture != 0) FreePanelImage(true);
#endif
    return;
  }
  reshade::api::resource_view backdrop{};
  if (window) {
    // DirectInput games (Kingdom Come: Deliverance II) read buffered key events, and ReShade drops all of
    // them while input is blocked, releases too: the shortcut's Ctrl and Home, still held as the window
    // opened, stayed down for the game (Esc then did nothing until Alt+Tab). So the game keeps its input
    // until no key is held, and sees those releases first.
    if (!g_input_taken) g_input_taken = NoKeyHeld() || GetTickCount64() - g_opened_ms >= 1000;
    if (g_input_taken) {
      bool typing = false;
#ifdef MFGUNLOCK_DWUI
      typing = g_dw_state > 0 && dw::WantsTextInput();
#endif
      const bool esc = runtime->is_key_pressed(VK_ESCAPE) && !ImGui::IsAnyItemActive() && !typing && !adv::Capturing();
      if (esc || RuntimeShortcutPressed(runtime)) {
        reshade::log::message(reshade::log::level::info, esc ? "mfgunlock: floating panel closed (Esc)."
                                                             : "mfgunlock: floating panel closed (shortcut).");
        g_open.store(false, std::memory_order_relaxed);
        return;
      }
      runtime->block_input_next_frame();
    }
    ImGui::GetIO().MouseDrawCursor = true;
  }
  backdrop = CaptureBackdrop(runtime);  // under the window, and under the notice while it shows
  // The design is drawn at 13 px text: everything is in its pixels, at ReShade's font size.
  // At 70 % of that (80 % until 1.12.2): the design's proportions, more compact over the game.
  constexpr float kCompact = .70f;
  // [Panel] WindowScale: larger for a TV across the room (field request, 2026-12-14).
  const float scale = ImGui::GetFontSize() / 13.f * kCompact * float(std::clamp(Setting(3), 50, 250)) / 100.f;
  bool open = true;
#ifdef MFGUNLOCK_DWUI
  if (DwReady()) {
    open = DrawWithRenderer(runtime, window, backdrop, scale, toast);
    if (window && !open) g_open.store(false, std::memory_order_relaxed);
    return;
  }
#endif
  ui::FloatingEm() = scale;
  ui::FloatingBase() = ImGui::GetStyle().FontSizeBase;
  ui::FloatingLineScale() = 1.f;
  ui::FloatingSemibold() = nullptr;
  if (window) open = DrawWindow(runtime, backdrop, backdrop != 0);
  if (toast > 0.f) DrawToast(toast, g_toast_remaining, false);
  if (window && !open) g_open.store(false, std::memory_order_relaxed);
}
}  // namespace internal

inline void Toggle() {
  using namespace internal;
  const bool open = !g_open.load(std::memory_order_relaxed);
  if (open && !g_registered.exchange(true)) {
    reshade::register_event<reshade::addon_event::reshade_overlay>(&OnOverlay);
    reshade::log::message(reshade::log::level::info, "mfgunlock: floating panel registered.");
  }
  g_input_taken = false;
  g_opened_ms = GetTickCount64();
  reshade::log::message(reshade::log::level::info, open ? "mfgunlock: floating panel opened." : "mfgunlock: floating panel closed.");
  g_open.store(open, std::memory_order_relaxed);
}

// Once a frame: the shortcut. From ReShade's present event and from its runtime's present: the XeMFG
// backend presents through XeFG and drives ReShade's runtime by hand (update_and_present_effect_runtime),
// which sends reshade_present but no present event. Both in one frame are fine: the shortcut reacts to the
// key going down, which only the first call sees.
inline void Tick() {
  if (internal::Enabled() && internal::ShortcutPressed()) Toggle();
  // The start-up notice is over and the window was never opened: no more ImGui frames for us.
  using namespace internal;
  if (g_toast.load(std::memory_order_relaxed) == 2 && !g_open.load(std::memory_order_relaxed)) {
    g_toast.store(0, std::memory_order_relaxed);
    if (g_registered.exchange(false)) reshade::unregister_event<reshade::addon_event::reshade_overlay>(&OnOverlay);
  }
}
inline void OnPresent(reshade::api::command_queue*, reshade::api::swapchain* swapchain, const reshade::api::rect*,
                      const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
  if (swapchain != nullptr) internal::g_present_space.store(static_cast<int>(swapchain->get_color_space()), std::memory_order_relaxed);
  Tick();
}
// The runtime's own key state first: it comes from the game window's messages, which ReShade's
// GetAsyncKeyState hook does not always reflect; GetAsyncKeyState (Tick) stays as the fallback.
inline void OnRuntimePresent(reshade::api::effect_runtime* runtime) {
  if (runtime != nullptr && internal::Enabled() && internal::RuntimeShortcutPressed(runtime)) Toggle();
  Tick();
}
// A runtime going away (the game closing or resetting its swap chain) takes the blur's copy with it.
inline void OnDestroyRuntime(reshade::api::effect_runtime* runtime) {
  if (runtime != nullptr && runtime == internal::g_backdrop.runtime) internal::FreeBackdrop(true);
#ifdef MFGUNLOCK_DWUI
  if (runtime != nullptr && runtime == internal::g_image.runtime) internal::FreePanelImage(true);
#endif
}
inline void Register() {
  {
    char line[128];
    std::snprintf(line, sizeof(line), "mfgunlock: floating panel shortcut: key %d, modifier %d, window %d.",
                  internal::Setting(1), internal::Setting(2), internal::Setting(0));
    reshade::log::message(reshade::log::level::info, line);
  }
  reshade::register_event<reshade::addon_event::present>(&OnPresent);
  reshade::register_event<reshade::addon_event::reshade_present>(&OnRuntimePresent);
  reshade::register_event<reshade::addon_event::destroy_effect_runtime>(&OnDestroyRuntime);
  // The start-up notice, once per game session, when the window and its shortcut are on.
  static bool shown = false;
  if (!shown && internal::Enabled() && !internal::ShortcutName().empty()) {
    shown = true;
    internal::g_toast.store(1, std::memory_order_relaxed);
    if (!internal::g_registered.exchange(true))
      reshade::register_event<reshade::addon_event::reshade_overlay>(&internal::OnOverlay);
  }
}
inline void Unregister() {
  reshade::unregister_event<reshade::addon_event::present>(&OnPresent);
  reshade::unregister_event<reshade::addon_event::reshade_present>(&OnRuntimePresent);
  reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(&OnDestroyRuntime);
  if (internal::g_registered.exchange(false))
    reshade::unregister_event<reshade::addon_event::reshade_overlay>(&internal::OnOverlay);
#ifdef MFGUNLOCK_DWUI
  internal::FreePanelImage(false);  // the device may be gone already; its runtime's destroy event freed it otherwise
  if (internal::g_dw_state > 0) mfgunlock::dwui::Shutdown();
  mfgunlock::dwui::ShutdownRenderer();
  internal::g_dw_state = 0;
#endif
}
// The panel's section (General page): on/off and the shortcut; they apply at once.
inline void DrawSettings() {
  if (!ui::SectionHeader(T(Str::kPanelWindowSection_w0), false)) return;
  ui::Card card("##panel_window_card");
  const bool changed = adv::Changed();
  adv::Draw(adv::kPanelWindow);
  adv::Changed() = changed;
  if (internal::Enabled() && !internal::g_open.load(std::memory_order_relaxed)) {
    ui::ButtonRow actions(1);
    if (actions(T(Str::kPanelWindowOpen_w8), nullptr)) Toggle();
  }
}
}  // namespace panelwin
