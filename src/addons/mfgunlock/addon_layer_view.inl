// SPDX-License-Identifier: MIT
// 1.13.1: the depth and motion view (layer_view.hpp): the inputs from frame generation's own NGX call or, with it
// off, from the game's Streamline tags; drawn at ReShade's present, under the panel. Included by addon.cpp; not a
// standalone file.
#ifndef MFGUNLOCK_ADDON_FRAGMENTS
#error "addon_layer_view.inl is included only by addon.cpp"
#endif

namespace layerviewdrive {
namespace lv = mfgunlock::layerview;
inline lv::View& TheView() {
  static auto* view = new lv::View;  // for the process: its textures may be on the GPU at exit
  return *view;
}
// For the panel: what the last drawn frame showed.
struct Shown {
  uint64_t tick = 0;
  lv::Source source = lv::Source::kNone;
  uint32_t depth_w = 0, depth_h = 0, motion_w = 0, motion_h = 0;
};
inline std::mutex g_shown_lock;
inline Shown g_shown;
inline std::atomic_bool g_not_d3d12{false};

// Streamline's scale takes a stored vector to the screen's 0..1 (as addon_dlss5.inl uses it).
inline void SetScale(lv::Frame& frame) {
  namespace fc = mfgunlock::framecount::internal;
  const float x = fc::g_sl_mvec_scale_x.load(std::memory_order_relaxed), y = fc::g_sl_mvec_scale_y.load(std::memory_order_relaxed);
  frame.motion_x = x != 0.f ? x : 1.f / static_cast<float>((std::max)(frame.motion_area.width, 1u));
  frame.motion_y = y != 0.f ? y : 1.f / static_cast<float>((std::max)(frame.motion_area.height, 1u));
}

// Before every NGX evaluation (HookedCoreEvaluate), NVIDIA's generator or XMX: only frame generation's has these names.
inline void BeforeEvaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* params) {
  if (!lv::Wanted() || list == nullptr || params == nullptr) return;
  namespace gen = mfgunlock::xmx::generator;
  if (gen::Resource(params, "DLSSG.Backbuffer") == nullptr) return;
  // Once per real frame: with multi-frame generation each generated frame has its call, with the same inputs.
  if (gen::Value<unsigned int>(params, "DLSSG.MultiFrameIndex", 0u) > 1) return;
  ID3D12Resource* const depth = gen::Resource(params, "DLSSG.Depth");
  ID3D12Resource* const motion = gen::Resource(params, "DLSSG.MVecs");
  // The state each arrives in, as XMX's own copies find it (xmx_generator.hpp, Capture).
  const auto state = [&](ID3D12Resource* r) {
    auto from = static_cast<D3D12_RESOURCE_STATES>(mfgunlock::tagstates::StateOf(r, gen::kInputState));
    constexpr auto kGraphicsOnly = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE |
                                   D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (list->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE && (from & kGraphicsOnly) != 0)
      from = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    return from;
  };
  const auto area = [&](const char* name, ID3D12Resource* r) {
    const auto a = gen::DeclaredArea(params, name, gen::Describe(r));
    return lv::Area{a.x, a.y, a.width, a.height};
  };
  lv::Frame frame;
  frame.source = lv::Source::kFrameGeneration;
  if (depth != nullptr) frame.depth_area = area("DLSSG.Depth", depth);
  if (motion != nullptr) frame.motion_area = area("DLSSG.MVecs", motion);
  frame.inverted = gen::Value<int>(params, "DLSSG.DepthInverted", 0) != 0;
  SetScale(frame);
  TheView().Capture(list, depth, state(depth), motion, state(motion), frame);
}

// The game's Streamline tags are copied for the view while it is on (nr_sl_guides.hpp; DLSS 5 may want them too).
inline void WantTags(bool on) {
  static bool ours = false;
  auto& wanted = mfgunlock::nr::slguides::g_wanted;
  if (on && !ours) ours = !wanted.exchange(true, std::memory_order_relaxed);
  if (!on && ours) {
    wanted.store(false, std::memory_order_relaxed);
    ours = false;
  }
}

inline void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect*,
                      const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
  static bool was_on = false;
  const auto mode = static_cast<lv::Mode>(lv::g_mode.load(std::memory_order_relaxed));
  const bool on = mode != lv::Mode::kOff;
  if (!on && !was_on) return;
  if (queue == nullptr || swapchain == nullptr) return;
  if (queue->get_device()->get_api() != reshade::api::device_api::d3d12) {
    g_not_d3d12.store(true, std::memory_order_relaxed);
    return;
  }
  g_not_d3d12.store(false, std::memory_order_relaxed);
  WantTags(on);
  if (on != was_on)
    reshade::log::message(reshade::log::level::info, on ? "mfgunlock: depth and motion view on." : "mfgunlock: depth and motion view off.");
  TheView().Collect(on);
  was_on = on;
  if (!on) return;

  lv::Frame frame;
  D3D12_RESOURCE_STATES depth_state = lv::internal::kRest, motion_state = lv::internal::kRest;
  if (!TheView().Latest(frame)) {
    mfgunlock::nr::slguides::Guide motion, depth;
    if (!mfgunlock::nr::slguides::Take(motion, depth)) return;
    frame.source = lv::Source::kTags;
    frame.depth = depth.resource;
    frame.motion = motion.resource;
    frame.depth_area = {depth.x, depth.y, depth.w, depth.h};
    frame.motion_area = {motion.x, motion.y, motion.w, motion.h};
    depth_state = depth.state;
    motion_state = motion.state;
    frame.inverted = mfgunlock::framecount::internal::g_sl_depth_inverted.load(std::memory_order_relaxed) == 1;
    SetScale(frame);
  }
  const auto color_space = swapchain->get_color_space();
  const auto encoding = color_space == reshade::api::color_space::hdr10_st2084           ? lv::Encoding::kPq
                        : color_space == reshade::api::color_space::extended_srgb_linear ? lv::Encoding::kScRgb
                                                                                         : lv::Encoding::kSdr;
  if (!TheView().Draw(reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()),
                      reinterpret_cast<ID3D12Resource*>(swapchain->get_current_back_buffer().handle),
                      D3D12_RESOURCE_STATE_PRESENT, mode, encoding, frame, depth_state, motion_state))
    return;
  std::lock_guard guard(g_shown_lock);
  g_shown = {GetTickCount64(), frame.source, frame.depth ? frame.depth_area.width : 0, frame.depth ? frame.depth_area.height : 0,
             frame.motion ? frame.motion_area.width : 0, frame.motion ? frame.motion_area.height : 0};
}
inline void OnDestroyDevice(reshade::api::device* device) {
  if (device != nullptr && device->get_api() == reshade::api::device_api::d3d12) TheView().Release();
}

inline void Register() {
  g_layer_view_evaluate.store(&BeforeEvaluate, std::memory_order_release);
  // After DLSS 5's and Frame Warp's, so neither works on the view.
  reshade::register_event<reshade::addon_event::present>(&OnPresent);
  reshade::register_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
}
inline void Unregister() {
  g_layer_view_evaluate.store(nullptr, std::memory_order_release);
  reshade::unregister_event<reshade::addon_event::present>(&OnPresent);
  reshade::unregister_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
}

// The Quality page's section.
inline void DrawSection() {
  using Str = mfgunlock::i18n::Str;
  using mfgunlock::i18n::T;
  mfgunlock::ui::Section(T(Str::kLayerView_v1), T(Str::kLayerViewDesc_v2));
  mfgunlock::ui::Card card("##layer_view_card");
  const char* choices[] = {T(Str::kOff_b4aa), T(Str::kLayerViewDepth_v3), T(Str::kLayerViewMotion_v4), T(Str::kLayerViewBoth_v5)};
  int mode = std::clamp(lv::g_mode.load(std::memory_order_relaxed), 0, 3);
  ImGui::SetNextItemWidth(-1.0f);
  if (mfgunlock::ui::Segmented("##layer_view", mode, choices, static_cast<int>(std::size(choices))))
    lv::g_mode.store(mode, std::memory_order_relaxed);
  if (mode == 0) return;
  if (mode != 2) mfgunlock::ui::Description(T(Str::kLayerViewDepthLegend_v6));
  if (mode != 1) mfgunlock::ui::Description(T(Str::kLayerViewMotionLegend_v7));
  Shown shown;
  {
    std::lock_guard guard(g_shown_lock);
    shown = g_shown;
  }
  if (g_not_d3d12.load(std::memory_order_relaxed)) {
    mfgunlock::ui::Notice(T(Str::kLayerViewD3d12_v8));
  } else if (TheView().problem() != lv::Problem::kNone) {
    mfgunlock::ui::Notice(T(Str::kLayerViewCannotDraw_v9));
  } else if (shown.tick == 0 || GetTickCount64() - shown.tick > 1000) {
    mfgunlock::ui::Notice(T(Str::kLayerViewNoData_v10));
  } else {
    char text[512];
    std::snprintf(text, sizeof(text),
                  T(shown.source == lv::Source::kFrameGeneration ? Str::kLayerViewFromFg_v11 : Str::kLayerViewFromTags_v12),
                  shown.depth_w, shown.depth_h, shown.motion_w, shown.motion_h);
    mfgunlock::ui::Description(text);
  }
}
}  // namespace layerviewdrive
