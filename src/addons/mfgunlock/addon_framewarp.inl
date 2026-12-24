// SPDX-License-Identifier: MIT
// 1.13.0 (Frame Warp): NVIDIA's Reflex 2 Frame Warp on any D3D12 game that gives Streamline its camera.
// Included by addon.cpp inside its anonymous namespace, after addon_provider.inl and before the panel.
//
// Each frame the display is about to get is turned, by NVIDIA's runtime (frame_warp_runtime.hpp), from the
// camera it was drawn with to where the mouse has moved the camera since. Nothing in here is written for one
// game; each fact comes from the game's own calls:
// - its camera: slSetConstants (cameraRight/Up/Fwd and cameraViewToClip), each frame by its Streamline id;
// - which way is up in its world: learned from how the camera's right axis moves (frame_warp_math.hpp WorldUp);
// - that the cameras built here are the game's: checked against its own clipToPrevClip (PrevClipCheck);
// - how far a mouse count turns the camera, and whether the frame shows the counts read before it or one frame
//   later: learned from the mouse and the camera together (MouseAxis, two at a time);
// - the mouse itself: the game's raw input, taken through MFG Unlock's own window (frame_warp_input.hpp);
// - which displayed frame is which: the game's PCL present marker, and each NVIDIA frame-generation evaluation's
//   DLSSG.MultiFrameIndex (addon_provider.inl), so a generated frame is warped from the camera it shows.
// The mouse calibration follows chasmlol's reflex2-framewarp-reshade (MIT), which first did this for one game.

namespace framewarp {
namespace adv = mfgunlock::ui::advanced;
namespace ui = mfgunlock::ui;
namespace math = mfgunlock::framewarp::math;
namespace input = mfgunlock::framewarp::input;
namespace runtime = mfgunlock::framewarp::runtime;

namespace internal {
enum Index : size_t { kEnabled, kMaxDegrees, kKeepHud, kHoldGrowPx, kDebug, kMaxLeadMs, kThirdPersonHold, kHoldMoving };
inline int Setting(Index i) { return _wtoi(adv::Current(adv::kFrameWarp[i]).c_str()); }
inline bool Enabled() { return Setting(kEnabled) != 0; }
inline std::wstring Ini() { return (mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini").wstring(); }

inline runtime::Host g_host;
inline std::atomic_bool g_located{false};

// ---- The game's frames, by Streamline frame id.
struct Frame {
  uint32_t id = 0;
  bool used = false;
  math::Axes camera{};
  math::Vec3 pos{};  // where it stood (cameraPos), used once g_positions agrees
  math::Mat4 proj{}, clip_to_prev{};
  bool inverted = false, reset = false;
  float mvec_scale[2]{};               // Streamline's mvecScale: its motion vectors in UV
  bool camera_motion_included = true;  // and whether they hold the camera's motion
  bool counted = false;  // the counts below are known
  int64_t x = 0, y = 0;  // the mouse counts the game had read when it gave this frame's camera
  uint64_t us = 0;       // when it gave it (input::NowUs)
};
inline constexpr uint32_t kFrames = 64;
inline std::mutex g_lock;  // the frames, the learning, the copies
inline Frame g_frames[kFrames];
inline uint32_t g_latest = 0;
inline uint64_t g_latest_tick = 0;
inline math::WorldUp g_up;
inline math::PrevClipCheck g_check;
inline math::PositionCheck g_positions;
// How far ahead of the camera the point it circles is (a third-person camera; 0 in first person): from the game's
// cameras, where the place moves by minus that times the change of the forward axis. Turned by the mouse past the
// newest camera, the camera circles that point.
inline double g_orbit = 0;
// [lag][axis]: lag 0, the frame shows the counts read before its camera was given; lag 1, those read a frame before.
inline math::MouseAxis g_mouse[2][2];
inline int g_lag = -1;

inline Frame* Find(uint32_t id) {
  Frame& f = g_frames[id % kFrames];
  return f.used && f.id == id ? &f : nullptr;
}

// ---- Which frame is on its way to the display.
inline std::atomic<uint32_t> g_present_frame{0};
inline std::atomic<uint64_t> g_present_tick{0};
// ---- The game's depth, picture before the HUD, and HUD, copied on its own command list when it tags them.
enum Kind { kDepth, kHudless, kUi, kMvec, kKinds };  // kMvec 1.13.0: the motion vectors (HoldMoving)
struct Copy {
  Microsoft::WRL::ComPtr<ID3D12Resource> resource;
  uint32_t frame = 0, w = 0, h = 0;
  uint64_t tick = 0;
};
struct Generated {
  unsigned index = 0, count = 0;
  uint64_t tick = 0;
  const Copy* hudless = nullptr;  // XMX's picture of this frame without the HUD, when it made one
  uint32_t frame = 0;             // the game's frame it leads up to, when its camera matched one
  bool matched = false;
};
// The presents' spacing (OnPresent, the presenting thread only): the last one's time and the average gap (in
// microseconds), and the share of presents under 1 ms after the one before.
inline uint64_t g_last_present_us = 0;
inline double g_interval_us = 0;
// The real frame whose frames are being shown, when the first of them came, how many frame generation makes of
// each, and the time from one real frame's first to the next's.
inline uint32_t g_batch_frame = 0, g_batch_count = 0;
inline uint64_t g_batch_start_us = 0, g_batch_came_us = 0;  // foretold, and as it came
// How fast the game's camera turns (radians a microsecond, smoothed) and the newest frame that said so.
inline double g_speed = 0;
inline uint32_t g_speed_frame = 0;
// The last presents that should have been warped: a bit each, 1 for one that could not be (newest lowest). Too many
// and Frame Warp pauses: frames warped and not, by turns, step back and forth in a turn (RESIDENT EVIL requiem,
// 2026-12-14: three in four unwarped, a four-frame judder).
inline uint64_t g_outcomes = 0;
inline uint64_t g_pause_until = 0, g_pauses = 0;
inline double g_real_interval_us = 0;
inline uint64_t g_lead_sum_us = 0, g_lead_count = 0;
// What the warps were, for the log (the presenting thread only): their sum in degrees, the sum of how far each
// moved from the one before, how far ahead of the camera drawn each turned to, and how many MaxLeadMs and
// MaxDegrees held back.
inline double g_warp_sum_deg = 0, g_jump_sum_deg = 0, g_ahead_sum_ms = 0, g_age_sum_ms = 0, g_last_heading = 0, g_last_pitch = 0;
inline uint64_t g_warp_count = 0, g_lead_held = 0, g_degrees_held = 0;
inline bool g_last_warped = false;
// The real frame due after the generated ones of `g_real_frame` were shown (its last generated frame popped).
inline uint32_t g_real_frame = 0;
inline uint64_t g_real_tick = 0;
inline std::mutex g_generated_lock;
inline std::deque<Generated> g_generated;
// XMX's generated pictures without the HUD (xmx_generator.hpp), each kept until 16 more were made: by then the
// present that warps it is long submitted. Under g_lock (CopyInto); `pending` waits for OnFrameGeneration.
inline constexpr int kGeneratedCopies = 16;
inline Copy g_generated_hudless[kGeneratedCopies];
inline uint32_t g_generated_next = 0;
inline const Copy* g_generated_pending = nullptr;
inline constexpr int kCopies = 3;
inline Copy g_copies[kKinds][kCopies];
struct Retired {
  Microsoft::WRL::ComPtr<ID3D12Resource> resource;
  uint64_t tick;
};
inline std::vector<Retired> g_retired;
// Where the depth plane of a depth with stencil goes on its way to a copy of it alone (g_lock).
inline Microsoft::WRL::ComPtr<ID3D12Resource> g_depth_staging;

// ---- What happened, for the log and the panel.
struct Counters {
  std::atomic<uint64_t> presents{0}, generated{0}, warped{0}, still{0}, learning{0}, no_mouse{0}, no_focus{0},
      no_frame{0}, no_depth{0}, refused{0}, hud{0}, hud_generated{0}, matched{0}, by_camera{0}, marker_other{0}, burst{0},
      paused{0}, from_game{0};
};
inline Counters g_counters;
inline std::atomic<uint64_t> g_constants_tick{0}, g_last_log{0};
inline std::atomic_bool g_constants_called{false};  // the game called slSetConstants at least once
inline std::atomic_bool g_d3d12{true};
// [FrameWarp] KeepHud for the game's render thread (the tag hook), refreshed at each Present: the settings' cache
// is the panel's thread's.
inline std::atomic_bool g_keep_hud{true};
// [FrameWarp] HoldNearCm in metres (Locate reads it).
inline std::atomic<float> g_hold_near_m{0.0f};
inline std::atomic_bool g_trace_on{false};  // [FrameWarp] TraceCsv
// [FrameWarp] ViewModel: the weapon (what is nearer than HoldNearCm, 60 cm when that is 0) laid over the warp.
inline std::atomic_bool g_viewmodel{false};
// 1.13.0: [FrameWarp] ThirdPersonLeadMs, the lead while the camera circles the player (A), and Holes, the holes
// behind what is near filled from the frames around (D).
inline std::atomic<uint64_t> g_third_lead_us{8000};
inline std::atomic_bool g_holes{true};
// 1.13.0: [FrameWarp] GeneratedMouseOnly, generated frames turned by the mouse alone (see OnPresent).
inline std::atomic_bool g_generated_mouse{true};
// 1.13.0: [FrameWarp] Background (INI only, off): the scene kept behind what is held (see OnPresent).
inline std::atomic_bool g_background{false};
// How many presents were turned with the third person's lead.
inline uint64_t g_third_count = 0;
// How many presents looked for what moves with the camera (HoldMoving: the game's motion vectors of their frame).
inline uint64_t g_moving_count = 0;
// Why it did not (Cyberpunk 2077 looked for it on none, 2026-12-15): motion vectors tagged on a direct list, on
// another list (not copied), copies that failed; presents without this frame's copy, without its frame, with a scale 0.
inline std::atomic<uint64_t> g_mv_tagged{0}, g_mv_other_list{0}, g_mv_copy_failed{0};
inline uint64_t g_mv_no_copy = 0, g_mv_no_frame = 0, g_mv_no_scale = 0;
// When the memory of what moved with the camera last faded, and how long it takes to fade to half.
inline uint64_t g_memory_us = 0;
inline constexpr double kMemoryHalfS = 0.15;  // 0.3 s left the running player's arms and legs trailing (2026-12-15)
// Third person as decided (the circling held for kThirdFrames game frames), and the frames it has disagreed for.
inline constexpr int kThirdFrames = 30;
inline bool g_third_on = false;
inline int g_third_run = 0;
// How far the mouse turns past the game's newest camera in third person, at most: the background behind the player is
// in no frame, and its strips grow with the turn (100 px at the screen's edge in a quick turn, 2026-12-15).
inline constexpr double kThirdMouseDegrees = 0.5;
// ThirdPersonHold: what is nearer than the point circled times this is held.
inline constexpr double kThirdHoldReach = 1.3;

// The mouse counts the game has read (`read`) and the counts that have arrived (`arrived`), both as sums since
// the start; false while MFG Unlock does not see the mouse.
inline bool Counts(bool arrived, int64_t& x, int64_t& y) {
  switch (input::CurrentMode()) {
    case input::Mode::kTaken: {
      if (arrived) return input::SumsAt(input::Newest(), x, y);
      const input::Counts c = input::Read();
      if (c.took == 0) {
        x = y = 0;
        return true;
      }
      return input::SumsAt(c.took, x, y);
    }
    case input::Mode::kReadOnly: {
      const input::Counts c = input::Read();
      x = c.x;
      y = c.y;
      return true;
    }
    default: return false;
  }
}

inline void Locate() {
  if (g_located.exchange(true)) return;
  wchar_t configured[MAX_PATH]{};
  GetPrivateProfileStringW(L"FrameWarp", L"RuntimePath", L"", configured, MAX_PATH, Ini().c_str());
  // [FrameWarp] HoldNearCm (INI only): what is nearer stays in place; 75 the default (1.13.0, as tuned in RESIDENT EVIL
  // requiem), 0 off. Held, the weapon left the
  // runtime to make up the scene beside it, hidden behind it in the frame drawn: a smear along its sights. With the
  // mouse read as frames are shown, a steady turn warps each frame by the same angle, and the weapon stays put anyway.
  // ([FrameWarp] Debug and HoldGrowPx are panel options, read as each frame is warped: Setting.)
  // [FrameWarp] ViewModel (INI only): 1 lays the weapon over the warp as the HUD is, unmoved, and gives the runtime
  // the scene behind it (from the next real frame, else the scene around it), rather than holding it in place for
  // the runtime to make up the scene beside it (the smear along the sights HoldNearCm alone left, 2026-12-13).
  g_viewmodel.store(GetPrivateProfileIntW(L"FrameWarp", L"ViewModel", 0, Ini().c_str()) != 0, std::memory_order_relaxed);
  int near_cm = GetPrivateProfileIntW(L"FrameWarp", L"HoldNearCm", 75, Ini().c_str());
  if (near_cm == 0 && g_viewmodel.load(std::memory_order_relaxed)) near_cm = 60;
  g_hold_near_m.store(std::clamp(near_cm, 0, 500) / 100.0f, std::memory_order_relaxed);
  // [FrameWarp] MaxLeadMs (panel, live: Setting): how far past the camera a frame was drawn with the warp may turn it, in ms;
  // 0 for no limit. With frame generation the frame shown is 40 ms and more old: turned all the way, a quick turn
  // warped it by more than ten degrees, the weapon (which turns with the camera) jumped 100 to 180 px from one frame
  // to the next and the runtime made up wide edges (Cyberpunk 2077, 2026-12-14). Held to a fixed lead every frame
  // is turned to the same moment after its camera, so a turn moves the weapon smoothly, not in jumps.
  // [FrameWarp] TraceCsv (INI only): 1 writes each present (when it was turned to, by how much, what happened) to
  // MFGUnlock-FrameWarp-trace.csv beside the INI, up to 100000 rows. A recording shows two or three of every
  // present at 60 fps and cannot tell a judder from its own sampling.
  g_trace_on.store(GetPrivateProfileIntW(L"FrameWarp", L"TraceCsv", 0, Ini().c_str()) != 0, std::memory_order_relaxed);
  // [FrameWarp] ThirdPersonLeadMs (INI only): the lead while the camera circles the player (the point it circles
  // more than five near planes ahead). There the camera moves as it turns, and a long lead widened the edges and the
  // halo the moving opens behind her (RESIDENT EVIL requiem, 2026-12-15: up to 5 degrees, a strip of 100 px).
  // [FrameWarp] Holes (INI only): 0 leaves the holes behind what is near to NVIDIA's runtime.
  g_generated_mouse.store(GetPrivateProfileIntW(L"FrameWarp", L"GeneratedMouseOnly", 1, Ini().c_str()) != 0,
                          std::memory_order_relaxed);
  g_background.store(GetPrivateProfileIntW(L"FrameWarp", L"Background", 0, Ini().c_str()) != 0,
                     std::memory_order_relaxed);
  const int third_ms = GetPrivateProfileIntW(L"FrameWarp", L"ThirdPersonLeadMs", 8, Ini().c_str());
  g_third_lead_us.store(uint64_t(std::clamp(third_ms, 0, 200)) * 1000, std::memory_order_relaxed);
  g_holes.store(GetPrivateProfileIntW(L"FrameWarp", L"Holes", 1, Ini().c_str()) != 0, std::memory_order_relaxed);
  g_host.Locate(mfgunlock::backend::Directory(), configured);
}

// ---- framecount.hpp's slSetConstants hook: the camera, and what it teaches.
inline void OnConstants(const sl::Constants& values, uint32_t id) {
  g_constants_called.store(true, std::memory_order_relaxed);
  const math::Axes camera{math::FromFloats(&values.cameraRight.x), math::FromFloats(&values.cameraUp.x),
                          math::FromFloats(&values.cameraFwd.x)};
  if (!math::Sound(camera)) return;
  int64_t x = 0, y = 0;
  const bool counted = Counts(false, x, y);
  // How late the camera is still the mouse's: until the first report the game had not read came (the time of the
  // call said 7 ms where the warp turned by what 40 ms and more of mouse had moved, 2026-12-14).
  uint64_t given_us = input::NowUs();
  if (input::CurrentMode() == input::Mode::kTaken) {
    const uint64_t took = input::Read().took;
    int64_t nx = 0, ny = 0;
    uint64_t next_us = 0;
    if (took != 0 && input::SumsAt(took + 1, nx, ny, &next_us) && next_us != 0 && next_us < given_us)
      given_us = next_us;
  }
  std::lock_guard guard(g_lock);
  g_constants_tick.store(GetTickCount64(), std::memory_order_relaxed);
  Frame& f = g_frames[id % kFrames];
  const bool again = f.used && f.id == id;  // a second viewport, or the same frame again: learn once
  f.id = id;
  f.used = true;
  f.camera = camera;
  f.pos = math::FromFloats(&values.cameraPos.x);
  if (!std::isfinite(f.pos.x) || !std::isfinite(f.pos.y) || !std::isfinite(f.pos.z)) f.pos = {};
  std::memcpy(f.proj.data(), &values.cameraViewToClip, 64);
  std::memcpy(f.clip_to_prev.data(), &values.clipToPrevClip, 64);
  f.inverted = values.depthInverted == sl::Boolean::eTrue;
  f.reset = values.reset == sl::Boolean::eTrue;
  f.mvec_scale[0] = values.mvecScale.x;
  f.mvec_scale[1] = values.mvecScale.y;
  f.camera_motion_included = values.cameraMotionIncluded == sl::Boolean::eTrue;
  if (!again) {
    f.counted = counted;
    f.x = x;
    f.y = y;
    f.us = given_us;
  }
  g_latest = id;
  g_latest_tick = GetTickCount64();
  if (again) return;
  g_up.Observe(camera);
  const Frame* before = Find(id - 1);
  if (before == nullptr || f.reset || !g_up.Known()) return;
  const double turn = (std::max)(math::AngleBetween(before->camera.fwd, camera.fwd),
                                 math::AngleBetween(before->camera.right, camera.right));
  g_check.Observe(camera, f.proj.data(), before->camera, before->proj.data(), f.clip_to_prev.data(), turn);
  // Where the cameras stood: checked at near points, fifty near planes ahead.
  {
    const int sign = math::ForwardSign(f.proj.data());
    const double near_plane = math::NearPlane(f.proj.data(), sign);
    if (near_plane > 0 && turn < 20 * math::kPi / 180) {
      const math::Vec3 moved = math::Sub(before->pos, f.pos);
      const double without = math::PrevClipMismatch(camera, f.proj.data(), before->camera, before->proj.data(),
                                                    f.clip_to_prev.data(), sign, nullptr, 50 * near_plane);
      const double with = math::PrevClipMismatch(camera, f.proj.data(), before->camera, before->proj.data(),
                                                 f.clip_to_prev.data(), sign, &moved, 50 * near_plane);
      const bool was = g_positions.Agrees();
      g_positions.Observe(with, without);
      // The point circled: pos = pivot - d * fwd, the pivot still from one frame to the next.
      const math::Vec3 dfwd = math::Sub(camera.fwd, before->camera.fwd), dpos = math::Sub(f.pos, before->pos);
      const double dd = math::Dot(dfwd, dfwd);
      if (turn > 0.5 * math::kPi / 180 && dd > 1e-10) {
        const double d = std::clamp(-math::Dot(dpos, dfwd) / dd, 0.0, 1000 * near_plane);
        g_orbit = g_orbit * 0.9 + d * 0.1;
        // Third person only once the circling has held for kThirdFrames turning frames, and first person again the
        // same way: aiming in first person the estimate peaked for a moment, and the lead changed between frames
        // (RESIDENT EVIL requiem, 2026-12-15: third person 490 presents in ten seconds of first person). Each frame
        // judged on its own estimate and the average both: the average stands still while the camera does not turn.
        const bool circling = d > 5 * near_plane && g_orbit > 5 * near_plane;
        g_third_run = circling == g_third_on ? 0 : g_third_run + 1;
        if (g_third_run >= kThirdFrames) {
          g_third_on = circling;
          g_third_run = 0;
        }
      }
      if (g_positions.Agrees() != was) {
        char text[200];
        std::snprintf(text, sizeof(text), "mfgunlock: Frame Warp: the game's camera positions %s (near points off "
                      "%.1f px with them, %.1f px without).", g_positions.Agrees() ? "are used now" : "are no longer used",
                      g_positions.LastWith(), g_positions.LastWithout());
        reshade::log::message(reshade::log::level::info, text);
      }
    }
  }
  const math::Orientation now = math::OrientationOf(camera, g_up.Up()), was = math::OrientationOf(before->camera, g_up.Up());
  // Near straight up or down the heading says little.
  if (std::fabs(now.pitch) > 75 * math::kPi / 180 || std::fabs(was.pitch) > 75 * math::kPi / 180) return;
  const double heading = math::Wrapped(now.heading - was.heading), pitch = now.pitch - was.pitch;
  if (!f.counted || !before->counted) return;
  g_mouse[0][0].Observe(double(f.x - before->x), heading);
  g_mouse[0][1].Observe(double(f.y - before->y), pitch);
  if (const Frame* older = Find(id - 2); older != nullptr && older->counted) {
    g_mouse[1][0].Observe(double(before->x - older->x), heading);
    g_mouse[1][1].Observe(double(before->y - older->y), pitch);
  }
  // The lag whose heading the mouse foretells; changed only when the other is clearly better.
  const int t0 = g_mouse[0][0].Trust(), t1 = g_mouse[1][0].Trust();
  const int lag = g_lag < 0 ? (g_mouse[0][0].Trusted() && t0 >= t1 ? 0 : g_mouse[1][0].Trusted() && t1 > t0 ? 1 : -1)
                            : (g_lag == 0 && t1 >= t0 + 8 && g_mouse[1][0].Trusted()) ? 1
                            : (g_lag == 1 && t0 >= t1 + 8 && g_mouse[0][0].Trusted()) ? 0
                                                                                      : g_lag;
  if (lag != g_lag) {
    char text[160];
    std::snprintf(text, sizeof(text), "mfgunlock: Frame Warp: the game shows the mouse %s (%.3g degrees a count).",
                  lag == 0 ? "of the same frame" : "one frame later", g_mouse[lag][0].PerCount() * 180 / math::kPi);
    reshade::log::message(reshade::log::level::info, text);
    g_lag = lag;
  }
}

// ---- framecount.hpp's slSetTag / slSetTagForFrame hooks. `frame` -1: the tag names no frame (the newest camera's).
inline bool CopyInto(Copy& copy, ID3D12Resource* source, D3D12_RESOURCE_STATES state, Kind kind,
                     ID3D12GraphicsCommandList* list) {
  const D3D12_RESOURCE_DESC sd = source->GetDesc();
  // A depth with stencil (RE Engine: R32G8X24, RESIDENT EVIL requiem, 2026-12-14; never copied, so never warped):
  // its depth plane alone, through a buffer, as R32_FLOAT.
  // One of 24 bits with stencil (D24_UNORM_S8_UINT): its depth plane's bits as R32_UINT, made R32_FLOAT at the warp
  // (a shader here would change the game's own command list).
  const bool bits24 = kind == kDepth && (sd.Format == DXGI_FORMAT_R24G8_TYPELESS ||
                                         sd.Format == DXGI_FORMAT_D24_UNORM_S8_UINT);
  const bool planar = bits24 || (kind == kDepth && (sd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                                                    sd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT));
  // Motion vectors of four channels (Cyberpunk 2077: R16G16B16A16_FLOAT, every copy refused, 2026-12-15): read as two.
  const bool mv4 = kind == kMvec && (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || sd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                                     sd.Format == DXGI_FORMAT_R32G32B32A32_FLOAT || sd.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS);
  const DXGI_FORMAT format =
      bits24   ? DXGI_FORMAT_R32_UINT
      : planar ? DXGI_FORMAT_R32_FLOAT
      : mv4    ? (sd.Format == DXGI_FORMAT_R32G32B32A32_FLOAT || sd.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS
                      ? DXGI_FORMAT_R32G32B32A32_FLOAT
                      : DXGI_FORMAT_R16G16B16A16_FLOAT)
               : mfgunlock::nr::slguides::internal::CopyFormat(sd.Format, kind == kDepth, kind == kHudless || kind == kUi);
  if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.MipLevels != 1 || sd.DepthOrArraySize != 1 ||
      sd.SampleDesc.Count != 1 || format == DXGI_FORMAT_UNKNOWN)
    return false;
  if (copy.resource) {
    const D3D12_RESOURCE_DESC cd = copy.resource->GetDesc();
    if (cd.Width != sd.Width || cd.Height != sd.Height || cd.Format != format) {
      g_retired.push_back({std::move(copy.resource), GetTickCount64()});
      copy.resource.Reset();
    }
  }
  if (!copy.resource) {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(source->GetDevice(IID_PPV_ARGS(&device)))) return false;
    D3D12_RESOURCE_DESC d = sd;
    d.Format = format;
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    d.Alignment = 0;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                               IID_PPV_ARGS(&copy.resource))))
      return false;
    static const wchar_t* kNames[] = {L"MFG Unlock Frame Warp depth", L"MFG Unlock Frame Warp picture before the HUD",
                                      L"MFG Unlock Frame Warp HUD", L"MFG Unlock Frame Warp motion vectors"};
    copy.resource->SetName(kNames[kind]);
  }
  using mfgunlock::nr::slguides::internal::Barrier;
  if (planar) {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(source->GetDevice(IID_PPV_ARGS(&device)))) return false;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device->GetCopyableFootprints(&sd, 0, 1, 0, &footprint, &rows, &row_size, &total);
    if (total == 0 || total == UINT64_MAX) return false;
    if (g_depth_staging && g_depth_staging->GetDesc().Width < total) {
      g_retired.push_back({std::move(g_depth_staging), GetTickCount64()});
      g_depth_staging.Reset();
    }
    if (!g_depth_staging) {
      D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC b{};
      b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      b.Width = total;
      b.Height = 1;
      b.DepthOrArraySize = 1;
      b.MipLevels = 1;
      b.SampleDesc.Count = 1;
      b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&g_depth_staging))))
        return false;
      g_depth_staging->SetName(L"MFG Unlock Frame Warp depth plane");
    }
    Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(list, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION plane{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    plane.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION into{g_depth_staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    into.PlacedFootprint = footprint;  // R32_TYPELESS: the depth plane's
    list->CopyTextureRegion(&into, 0, 0, 0, &plane, nullptr);
    Barrier(list, g_depth_staging.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from = into;
    from.PlacedFootprint.Footprint.Format = format;
    D3D12_TEXTURE_COPY_LOCATION to{copy.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.SubresourceIndex = 0;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Barrier(list, g_depth_staging.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
  }
  Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  Barrier(list, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(copy.resource.Get(), source);
  Barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
  Barrier(list, copy.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  return true;
}
inline void OnTags(const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* command_buffer, int64_t frame) {
  if (tags == nullptr || command_buffer == nullptr) return;
  auto* list = reinterpret_cast<ID3D12GraphicsCommandList*>(command_buffer);
  // Only on a direct list: a compute list takes no pixel-shader states in its barriers.
  if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
    for (uint32_t i = 0; i < count && i < 64; ++i)
      if (tags[i].type == sl::kBufferTypeMotionVectors) g_mv_other_list.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  std::lock_guard guard(g_lock);
  const uint64_t now = GetTickCount64();
  const uint32_t id = frame >= 0 ? static_cast<uint32_t>(frame) : g_latest;
  for (size_t i = 0; i < g_retired.size();)
    if (now - g_retired[i].tick > 2000) g_retired.erase(g_retired.begin() + static_cast<std::ptrdiff_t>(i));
    else ++i;
  for (uint32_t i = 0; i < count && i < 64; ++i) {
    const sl::ResourceTag& tag = tags[i];
    const int kind = tag.type == sl::kBufferTypeDepth            ? kDepth
                     : tag.type == sl::kBufferTypeHUDLessColor     ? kHudless
                     : tag.type == sl::kBufferTypeUIColorAndAlpha ? kUi
                     : tag.type == sl::kBufferTypeMotionVectors   ? kMvec
                                                                  : -1;
    if (kind < 0 || tag.resource == nullptr || tag.resource->native == nullptr || tag.resource->state == UINT_MAX) continue;
    if ((kind == kHudless || kind == kUi) && !g_keep_hud.load(std::memory_order_relaxed)) continue;
    if (kind == kMvec && Setting(kHoldMoving) == 0) continue;
    if (kind == kMvec) g_mv_tagged.fetch_add(1, std::memory_order_relaxed);
    // The oldest of the three; one for this frame already is copied again.
    Copy* slot = &g_copies[kind][0];
    for (Copy& c : g_copies[kind]) {
      if (c.tick != 0 && c.frame == id) {
        slot = &c;
        break;
      }
      if (c.tick < slot->tick) slot = &c;
    }
    auto* source = static_cast<ID3D12Resource*>(tag.resource->native);
    if (!CopyInto(*slot, source, static_cast<D3D12_RESOURCE_STATES>(tag.resource->state), static_cast<Kind>(kind), list)) {
      slot->tick = 0;
      if (kind == kMvec) g_mv_copy_failed.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    const D3D12_RESOURCE_DESC d = source->GetDesc();
    const bool whole = tag.extent.width == 0 || tag.extent.height == 0 || tag.extent.left != 0 || tag.extent.top != 0;
    slot->frame = id;
    slot->w = whole ? static_cast<uint32_t>(d.Width) : tag.extent.width;
    slot->h = whole ? d.Height : tag.extent.height;
    slot->tick = now;
  }
}
// The copy of `kind` for frame `id`; with `any`, else the newest of the last half second.
inline const Copy* CopyFor(Kind kind, uint32_t id, bool any) {
  const uint64_t now = GetTickCount64();
  const Copy* newest = nullptr;
  for (const Copy& c : g_copies[kind]) {
    if (c.tick == 0 || !c.resource || now - c.tick > 500) continue;
    if (c.frame == id) return &c;
    if (newest == nullptr || c.tick > newest->tick) newest = &c;
  }
  return any ? newest : nullptr;
}

// ---- framecount.hpp's slPCLSetMarker hook.
inline void OnMarker(sl::PCLMarker marker, uint32_t frame) {
  if (marker != sl::PCLMarker::ePresentStart) return;
  g_present_frame.store(frame, std::memory_order_relaxed);
  g_present_tick.store(GetTickCount64(), std::memory_order_release);
}

// ---- addon_provider.inl: each evaluation of NVIDIA's frame generation makes one generated frame.
inline void OnFrameGeneration(ID3D12GraphicsCommandList*, const NVSDK_NGX_Parameter* p) {
  if (p == nullptr) return;
  unsigned index = 0, count = 0;
  p->Get("DLSSG.MultiFrameIndex", &index);
  p->Get("DLSSG.MultiFrameCount", &count);
  if (index == 0 || count == 0 || index > count) {
    index = 1;
    count = (std::max)(count, 1u);
  }
  // Which of the game's frames this is: the evaluation's ClipToPrevClip is the one the game gave with that frame's
  // camera. (Streamline presents on a thread of its own, behind the game: by then the game's newest present marker
  // can name the next frame, and a frame warped from the next one's camera jumped back and forth in a recording,
  // 2026-12-13, the motion going -4, +1, +1, -4 pixels on a slow turn.)
  const Copy* hudless = nullptr;
  uint32_t frame = 0;
  bool matched = false;
  void* matrix = nullptr;
  const bool has_matrix = p->Get("DLSSG.ClipToPrevClip", &matrix) == NVSDK_NGX_Result_Success && matrix != nullptr;
  {
    std::lock_guard guard(g_lock);
    hudless = std::exchange(g_generated_pending, nullptr);
    if (has_matrix) {
      const auto* m = static_cast<const float*>(matrix);
      double best = 1e-4;
      for (const Frame& f : g_frames) {
        if (!f.used) continue;
        double off = 0, off_t = 0;
        for (int r = 0; r < 4; ++r)
          for (int k = 0; k < 4; ++k) {
            off = (std::max)(off, double(std::fabs(m[r * 4 + k] - f.clip_to_prev[r * 4 + k])));
            off_t = (std::max)(off_t, double(std::fabs(m[r * 4 + k] - f.clip_to_prev[k * 4 + r])));
          }
        const double o = (std::min)(off, off_t);
        // The newest of equals (a camera standing still gives the same matrix frame after frame).
        if (o < best || (o <= best && matched && f.id > frame)) {
          best = o;
          frame = f.id;
          matched = true;
        }
      }
    }
  }
  g_counters.matched.fetch_add(matched ? 1 : 0, std::memory_order_relaxed);
  static std::atomic_flag said = ATOMIC_FLAG_INIT;
  if (!matched && !said.test_and_set())
    reshade::log::message(reshade::log::level::info,
                          has_matrix ? "mfgunlock: Frame Warp: a generated frame's ClipToPrevClip matches none of the "
                                       "game's frames; the present marker names its frame."
                                     : "mfgunlock: Frame Warp: frame generation gives no ClipToPrevClip; the present "
                                       "marker names each frame.");
  std::lock_guard guard(g_generated_lock);
  if (g_generated.size() >= 8) g_generated.pop_front();
  g_generated.push_back({index, count, GetTickCount64(), hudless, frame, matched});
}

// ---- xmx_generator.hpp: the generated picture before the real frame's HUD goes over it, on the evaluation's list.
inline void OnGeneratedHudless(ID3D12GraphicsCommandList* list, ID3D12Resource* picture, D3D12_RESOURCE_STATES state) {
  if (list == nullptr || picture == nullptr || !g_keep_hud.load(std::memory_order_relaxed)) return;
  if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
  std::lock_guard guard(g_lock);
  Copy& slot = g_generated_hudless[g_generated_next++ % kGeneratedCopies];
  if (!CopyInto(slot, picture, state, kHudless, list)) {
    slot.tick = 0;
    g_generated_pending = nullptr;
    return;
  }
  const D3D12_RESOURCE_DESC d = picture->GetDesc();
  slot.w = static_cast<uint32_t>(d.Width);
  slot.h = d.Height;
  slot.tick = GetTickCount64();
  g_generated_pending = &slot;
}

// ---- One present's outcome, for the pause and the trace ([FrameWarp] TraceCsv).
enum class Outcome { kNone, kWarped, kStill, kFailed, kPaused };
inline FILE* g_trace = nullptr;
inline uint64_t g_trace_rows = 0;
struct Record {
  uint64_t present_us = 0, sample_us = 0;
  double drawn_us = 0, target_us = 0, shown_us = 0, game_ms = 0, mouse_ms = 0, heading_deg = 0, pitch_deg = 0;
  uint32_t count = 0, index = 0, id = 0;
  Outcome outcome = Outcome::kNone;
  const char* why = "";
  ~Record() {
    // The overlay's latency (perf_overlay.inl): how long after its mouse each frame was shown, as drawn and warped;
    // of the frames turned only (a frame left still, with the mouse still, said the same before and after).
    if (outcome == Outcome::kWarped && drawn_us > 0 && target_us > drawn_us && double(present_us) > drawn_us &&
        double(present_us) - drawn_us < 200000) {
      const double before = (double(present_us) - drawn_us) / 1000.0;
      // Held to MaxDegrees, the frame shows the camera part of the way to its target only.
      const double shown = shown_us > drawn_us ? shown_us : target_us;
      const double after = (std::max)(0.0, (double(present_us) - shown) / 1000.0);
      auto& l = perfosd::internal::g_warp_latency;
      const bool fresh = GetTickCount64() - l.tick.load(std::memory_order_relaxed) < 1000;
      const auto ease = [fresh](std::atomic<float>& a, double v) {
        a.store(fresh ? float(a.load(std::memory_order_relaxed) * 0.98 + v * 0.02) : float(v), std::memory_order_relaxed);
      };
      ease(l.before_ms, before);
      ease(l.after_ms, after);
      l.tick.store(GetTickCount64(), std::memory_order_relaxed);
    }
    if (outcome == Outcome::kWarped || outcome == Outcome::kFailed) {
      g_outcomes = (g_outcomes << 1) | (outcome == Outcome::kFailed ? 1u : 0u);
      const int failed = __popcnt(static_cast<unsigned>(g_outcomes & 0xFFFFFFFFu));
      if (failed >= 6) {
        g_pause_until = GetTickCount64() + 1000;
        g_outcomes = 0;
        if (g_pauses++ < 20) {
          char text[160];
          std::snprintf(text, sizeof(text),
                        "mfgunlock: Frame Warp: %d of the last 32 frames could not be warped (the last: %s); paused for a "
                        "second, rather than frames warped and not by turns.",
                        failed, why);
          reshade::log::message(reshade::log::level::info, text);
        }
      }
    }
    if (!g_trace_on.load(std::memory_order_relaxed)) return;
    if (g_trace == nullptr) {
      const std::filesystem::path path = std::filesystem::path(Ini()).parent_path() / L"MFGUnlock-FrameWarp-trace.csv";
      if (_wfopen_s(&g_trace, path.c_str(), L"w") != 0 || g_trace == nullptr) {
        g_trace_on.store(false);
        return;
      }
      setvbuf(g_trace, nullptr, _IOFBF, 1 << 20);
      std::fprintf(g_trace, "present_us,count,index,id,sample_us,drawn_us,target_us,game_ms,mouse_ms,heading_deg,"
                            "pitch_deg,outcome,why\n");
    }
    static const char* kNames[] = {"none", "warped", "still", "failed", "paused"};
    std::fprintf(g_trace, "%llu,%u,%u,%u,%llu,%.0f,%.0f,%.3f,%.3f,%.4f,%.4f,%s,\"%s\"\n", (unsigned long long)present_us,
                 count, index, id, (unsigned long long)sample_us, drawn_us, target_us, game_ms, mouse_ms, heading_deg,
                 pitch_deg, kNames[static_cast<int>(outcome)], why);
    // About ten minutes at 150 presents a second, then the file is closed.
    if (++g_trace_rows >= 100000) {
      std::fclose(g_trace);
      g_trace = nullptr;
      g_trace_on.store(false);
    } else if (g_trace_rows % 1024 == 0) {
      // A game that quits never closes it: what was still in the buffer was lost, the last 50 s of a test and a
      // row cut in half (Resident Evil Requiem, 2026-12-14).
      std::fflush(g_trace);
    }
  }
};

inline void LogNow() {
  const uint64_t now = GetTickCount64();
  uint64_t last = g_last_log.load(std::memory_order_relaxed);
  if (now - last < 10000 || !g_last_log.compare_exchange_strong(last, now)) return;
  if (last == 0) return;  // the first ten seconds start now
  auto& c = g_counters;
  char text[4096];
  std::lock_guard guard(g_lock);
  std::snprintf(text, sizeof(text),
                "mfgunlock: Frame Warp: %llu presents (%llu generated), warped %llu, still %llu, learning %llu, no mouse "
                "%llu, not in front %llu, no camera %llu, no depth %llu, refused %llu, HUD kept %llu; up %s, camera "
                "check %d/%d (off %.1f px), positions %d/%d (circling %.2f), lag %d, mouse x %d y %d (%.4g / %.4g deg a count), busy %llu; HUD found %llu (in generated frames %llu), HUD kept from the last %llu (scene under it %llu) (%.1f%% of the picture); not warped for want of the HUD %llu; held near %.1f%%; frames named by frame generation's camera %llu (the present marker named another for %llu), evaluations matched %llu; presents under 1 ms after the last %llu, mouse read %.1f ms back (average gap %.2f ms); warp %.2f deg on average, %.2f deg from one frame to the next, to %.1f ms past the camera drawn (shown %.1f ms after it), lead shortened %llu, held to MaxDegrees %llu; turned to the game's own newer camera %llu; paused %llu; edges from the next real frame %llu, from the one before %llu, holes behind near things filled on %llu; third person %llu (lead %llu ms); weapon laid over %llu; what moves with the camera looked for on %llu (motion vectors tagged %llu, on other lists %llu, copies failed %llu; none of the frame %llu, frame unknown %llu, no scale %llu), by colour on %llu (in all); the scene kept behind what is held shown on %llu (in all).",
                (unsigned long long)c.presents.load(), (unsigned long long)c.generated.load(),
                (unsigned long long)c.warped.load(), (unsigned long long)c.still.load(),
                (unsigned long long)c.learning.load(), (unsigned long long)c.no_mouse.load(),
                (unsigned long long)c.no_focus.load(), (unsigned long long)c.no_frame.load(),
                (unsigned long long)c.no_depth.load(), (unsigned long long)c.refused.load(),
                (unsigned long long)c.hud.load(), g_up.Known() ? "known" : "unknown", g_check.Score(),
                math::PrevClipCheck::kOn, g_check.LastOff(), g_positions.Score(), math::PositionCheck::kOn, g_orbit, g_lag, g_lag >= 0 ? g_mouse[g_lag][0].Trust() : 0,
                g_lag >= 0 ? g_mouse[g_lag][1].Trust() : 0,
                g_lag >= 0 ? g_mouse[g_lag][0].PerCount() * 180 / math::kPi : 0.0,
                g_lag >= 0 ? g_mouse[g_lag][1].PerCount() * 180 / math::kPi : 0.0,
                (unsigned long long)g_host.busy(), (unsigned long long)g_host.hud_found(),
                (unsigned long long)c.hud_generated.load(),
                (unsigned long long)g_host.hud_reused(), (unsigned long long)g_host.hud_composed(),
                g_host.hud_share_permille() / 10.0, (unsigned long long)g_host.no_hud(), g_host.held_permille() / 10.0,
                (unsigned long long)c.by_camera.load(), (unsigned long long)c.marker_other.load(),
                (unsigned long long)c.matched.load(), (unsigned long long)c.burst.load(),
                g_lead_count ? g_lead_sum_us / 1000.0 / double(g_lead_count) : 0.0, g_interval_us / 1000.0,
                g_warp_count ? g_warp_sum_deg / double(g_warp_count) : 0.0,
                g_warp_count ? g_jump_sum_deg / double(g_warp_count) : 0.0,
                g_warp_count ? g_ahead_sum_ms / double(g_warp_count) : 0.0,
                g_warp_count ? g_age_sum_ms / double(g_warp_count) : 0.0, (unsigned long long)g_lead_held,
                (unsigned long long)g_degrees_held, (unsigned long long)c.from_game.load(),
                (unsigned long long)c.paused.load(), (unsigned long long)g_host.edges_newer(),
                (unsigned long long)g_host.edges_older(), (unsigned long long)g_host.holes(),
                (unsigned long long)g_third_count,
                (unsigned long long)(g_third_lead_us.load(std::memory_order_relaxed) / 1000),
                (unsigned long long)g_host.layered(), (unsigned long long)g_moving_count,
                (unsigned long long)g_mv_tagged.exchange(0), (unsigned long long)g_mv_other_list.exchange(0),
                (unsigned long long)g_mv_copy_failed.exchange(0), (unsigned long long)g_mv_no_copy,
                (unsigned long long)g_mv_no_frame, (unsigned long long)g_mv_no_scale,
                (unsigned long long)g_host.by_colour(), (unsigned long long)g_host.background());
  g_lead_sum_us = g_lead_count = 0;
  g_warp_sum_deg = g_jump_sum_deg = g_ahead_sum_ms = g_age_sum_ms = 0;
  g_warp_count = g_lead_held = g_degrees_held = 0;
  g_third_count = 0;
  g_moving_count = 0;
  g_mv_no_copy = g_mv_no_frame = g_mv_no_scale = 0;
  reshade::log::message(reshade::log::level::info, text);
  for (auto* counter : {&c.presents, &c.generated, &c.warped, &c.still, &c.learning, &c.no_mouse, &c.no_focus,
                        &c.no_frame, &c.no_depth, &c.refused, &c.hud, &c.hud_generated, &c.matched, &c.by_camera, &c.marker_other, &c.burst,
                        &c.paused, &c.from_game})
    counter->store(0, std::memory_order_relaxed);
}

inline Microsoft::WRL::ComPtr<ID3D12CommandQueue> g_queue;  // the queue that presents, for Release
// A fault inside NVIDIA's runtime or a D3D12 call of the warp ends Frame Warp, not the game. After one the host's
// lock may still be held: it is not called again (OnDestroySwapchain skips Release).
inline std::atomic_bool g_faulted{false};
inline int GuardedWarp(ID3D12CommandQueue* queue, const runtime::Inputs& in) {
  unsigned long code = 0;
  __try {
    return g_host.Warp(queue, in) ? 1 : 0;
  } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    g_faulted.store(true);
    g_host.Crashed(code);
    return -1;
  }
}
}  // namespace internal

// ReShade's present event: every frame the display gets, generated ones too, before ReShade's effects and overlay.
inline void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect*,
                      const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
  using namespace internal;
  if (!Enabled() || queue == nullptr || swapchain == nullptr) return;
  if (queue->get_device()->get_api() != reshade::api::device_api::d3d12) {
    g_d3d12.store(false, std::memory_order_relaxed);
    return;
  }
  g_d3d12.store(true, std::memory_order_relaxed);
  auto& c = g_counters;
  c.presents.fetch_add(1, std::memory_order_relaxed);
  LogNow();
  const HWND window = static_cast<HWND>(swapchain->get_hwnd());
  input::SetWindow(window);
  // Not at load: Start makes a thread and waits for it, which under the loader lock would never return.
  // 2.1.0: nor before the game's first slSetConstants. Without a camera nothing is ever warped, and the game's mouse
  // was taken over for nothing.
  if (g_constants_called.load(std::memory_order_relaxed)) {
    static std::once_flag started;
    std::call_once(started, [] { input::Start(g_self_module); });
  }
  g_keep_hud.store(Setting(kKeepHud) != 0, std::memory_order_relaxed);
  Locate();
  // Generated or not: an evaluation of NVIDIA's frame generation in the last 100 ms not yet matched to a present.
  Generated generated{};
  {
    std::lock_guard guard(g_generated_lock);
    const uint64_t now = GetTickCount64();
    while (!g_generated.empty() && now - g_generated.front().tick > 100) g_generated.pop_front();
    // The real frame due after the last generated one comes next, even when the next real frame's evaluations are
    // queued already: frame generation needs that next frame for them, so it can evaluate the first before it hands
    // this one over. Taken by the real frame, the first generated one's evaluation named it, and each present of
    // the batch was turned from another's camera (Crimson Desert, 2026-12-14: generated 1, real, generated 2, 3, in
    // 825 of 7586 warped presents a step back in time).
    const bool real_due = g_real_tick != 0 && now - g_real_tick < 100;
    if (!real_due && !g_generated.empty()) {
      generated = g_generated.front();
      g_generated.pop_front();
    }
    // A matched frame: the generated ones lead up to it, and it comes right after the last of them.
    if (generated.count != 0 && generated.matched && generated.index == generated.count) {
      g_real_frame = generated.frame;
      g_real_tick = now;
    } else if (generated.count == 0 && real_due) {
      generated.frame = g_real_frame;
      generated.matched = true;
      g_real_tick = 0;
    }
  }
  if (generated.count != 0) c.generated.fetch_add(1, std::memory_order_relaxed);
  // Only while the game is in front: its mouse is someone else's otherwise.
  const HWND front = GetForegroundWindow();
  if (front == nullptr || GetAncestor(front, GA_ROOT) != GetAncestor(window, GA_ROOT)) {
    c.no_focus.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  // Each present's outcome: for the trace, and so warped and unwarped frames never take turns (item 2).
  Record record;
  record.present_us = input::NowUs();
  record.count = generated.count;
  record.index = generated.index;
  // Paused: too many of the last frames could not be warped; all of them go out as drawn for a while.
  if (GetTickCount64() < g_pause_until) {
    c.paused.fetch_add(1, std::memory_order_relaxed);
    record.outcome = Outcome::kPaused;
    return;
  }
  // When to turn this frame to. Frame generation hands over a real frame's frames in a burst (Cyberpunk 2077 with
  // XMX, 2026-12-13: three presents in four under 1 ms after the one before) and spaces them out on the way to the
  // display: the mouse of the moment, the same for all of them, turned the camera only once a real frame (a recording
  // looked like 30 fps). So the k-th of a real frame's n frames is turned to n - k steps before the first of them
  // came, a step being a real frame's time over n: the real one to that moment, each generated one a step further
  // back. Counted from the first of them, not from each present: one present in four came on its own, and read from
  // its own time it turned that frame past the next (a slow turn stepped back, 2026-12-14). When the first of them
  // comes is foretold from the last (a real frame's time on), and the foretelling moves a sixth of the way to when it
  // came: the GPU finishing a little early or late moves the moments the frames are turned to by that sixth only.
  const uint64_t now_us = record.present_us;
  if (g_last_present_us != 0) {
    const double gap = double(now_us - g_last_present_us);
    if (gap < 50000) g_interval_us = g_interval_us == 0 ? gap : g_interval_us * 0.98 + gap * 0.02;
    if (gap < 1000) c.burst.fetch_add(1, std::memory_order_relaxed);
  }
  g_last_present_us = now_us;
  uint64_t sample_us = now_us;
  if (generated.matched) {
    if (generated.frame != g_batch_frame || g_batch_start_us == 0) {
      const bool next = g_batch_start_us != 0 && generated.frame == g_batch_frame + 1;
      if (next) {
        const double real = double(now_us - g_batch_came_us);
        if (real < 100000) g_real_interval_us = g_real_interval_us == 0 ? real : g_real_interval_us * 0.9 + real * 0.1;
      }
      const double foretold = double(g_batch_start_us) + g_real_interval_us;
      const double off = double(now_us) - foretold;
      g_batch_start_us = next && g_real_interval_us > 0 && std::fabs(off) < g_real_interval_us / 2
                             ? static_cast<uint64_t>(foretold + off / 6)
                             : now_us;
      g_batch_came_us = now_us;
      g_batch_frame = generated.frame;
    }
    if (generated.count != 0) g_batch_count = generated.count;
    const uint32_t n = g_batch_count + 1;
    const uint32_t k = generated.count != 0 ? (std::min)(generated.index, g_batch_count) : n;
    const double step = (std::min)(g_real_interval_us / double(n), 20000.0);
    const double at = double(g_batch_start_us) - double(n - k) * step;
    if (at > 0 && at < double(now_us)) sample_us = static_cast<uint64_t>(at);
  }
  g_lead_sum_us += now_us - sample_us;
  g_lead_count += 1;
  record.sample_us = sample_us;
  runtime::Inputs in;
  {
    std::lock_guard guard(g_lock);
    if (!g_up.Known() || !g_check.Agrees()) {
      c.learning.fetch_add(1, std::memory_order_relaxed);
      record.outcome = Outcome::kNone;  // nothing is warped yet: no turns to take
      record.why = "the camera not yet understood";
      return;
    }
    // The frame being presented: the one frame generation's camera named; else the game's present marker when it
    // sends one; else its newest camera.
    const uint64_t now = GetTickCount64();
    const bool marked = now - g_present_tick.load(std::memory_order_acquire) < 500;
    const uint32_t id = generated.matched ? generated.frame
                        : marked          ? g_present_frame.load(std::memory_order_relaxed)
                                          : g_latest;
    record.id = id;
    if (generated.matched) c.by_camera.fetch_add(1, std::memory_order_relaxed);
    if (generated.matched && marked && g_present_frame.load(std::memory_order_relaxed) != id)
      c.marker_other.fetch_add(1, std::memory_order_relaxed);
    // Whose counts and moment a frame's camera holds: its own, or (the game shows the mouse a frame later) the one
    // before's.
    const int lag = g_lag == 1 ? 1 : 0;
    const auto holder = [&](uint32_t k) -> const Frame* {
      const Frame* h = Find(lag == 1 ? k - 1 : k);
      return h != nullptr && h->us != 0 ? h : nullptr;
    };
    const Frame* f = Find(id);
    const Frame* before = generated.count != 0 ? Find(id - 1) : nullptr;
    if (f == nullptr || f->reset || holder(id) == nullptr || now - g_latest_tick > 500 ||
        (generated.count != 0 && (before == nullptr || holder(id - 1) == nullptr))) {
      c.no_frame.fetch_add(1, std::memory_order_relaxed);
      // No camera for half a second: a menu or a pause, not a frame that failed among warped ones.
      record.outcome = now - g_latest_tick > 500 ? Outcome::kNone : Outcome::kFailed;
      record.why = "no camera for it";
      return;
    }
    // The camera the frame shows, and when it was the mouse's.
    math::Axes drawn = f->camera;
    // Where the cameras stood, when the game's positions are known to be that (g_positions); else all at one place,
    // a turn only.
    const bool placed = g_positions.Agrees();
    const auto place = [placed](const Frame* x) { return placed ? x->pos : math::Vec3{}; };
    math::Vec3 drawn_pos = place(f);
    double drawn_us = double(holder(id)->us);
    const double t = generated.count != 0 ? double(generated.index) / double(generated.count + 1) : 1.0;
    if (generated.count != 0) {
      drawn = math::Partway(before->camera, f->camera, t);
      drawn_pos = math::Between(place(before), place(f), t);
      const double was_us = double(holder(id - 1)->us);
      drawn_us = was_us + (drawn_us - was_us) * t;
    }
    record.drawn_us = drawn_us;
    // How fast the game's camera turns (radians a microsecond), from its two newest cameras.
    if (g_latest != g_speed_frame) {
      const Frame *a = Find(g_latest - 1), *b = Find(g_latest), *ha = holder(g_latest - 1), *hb = holder(g_latest);
      if (a != nullptr && b != nullptr && ha != nullptr && hb != nullptr && hb->us > ha->us && !b->reset) {
        const double turn = (std::max)(math::AngleBetween(a->camera.fwd, b->camera.fwd),
                                       math::AngleBetween(a->camera.right, b->camera.right));
        const double speed = turn / double(hb->us - ha->us);
        g_speed = g_speed == 0 ? speed : g_speed * 0.6 + speed * 0.4;
      }
      g_speed_frame = g_latest;
    }
    // How far past the camera drawn: [FrameWarp] MaxLeadMs, shortened in a quick turn so the turn stays within
    // MaxDegrees (each frame then shows the same moment after its camera; cut at MaxDegrees, neighbours did not).
    const double most = std::clamp(Setting(kMaxDegrees), 1, 30) * math::kPi / 180;
    double lead_us = double(std::clamp(Setting(kMaxLeadMs), 0, 200)) * 1000;
    if (lead_us == 0) lead_us = 1e9;
    // Third person: the camera circles a point ahead of it (A).
    const double near_plane = math::NearPlane(f->proj.data(), math::ForwardSign(f->proj.data()));
    const bool third = placed && near_plane > 0 && g_third_on;
    if (third) {
      lead_us = (std::min)(lead_us, double(g_third_lead_us.load(std::memory_order_relaxed)));
      g_third_count += 1;
    }
    if (g_speed > 0 && lead_us > 0.8 * most / g_speed) {
      lead_us = 0.8 * most / g_speed;
      g_lead_held += 1;
    }
    // (Not held to the real frame it leads up to: tried 2026-12-15, the last generated frames of each batch then
    // stood at that moment, turned less and less, and the real frame jumped 20 ms on, a sawtooth every batch: 9.7,
    // 8.8, 6.6, 4.4, 2.2, then 10 degrees, RESIDENT EVIL requiem.)
    const double target_us = (std::min)(double(sample_us), drawn_us + lead_us);
    record.target_us = target_us;
    // Its moment no later than its camera's: nothing to turn (never back).
    if (target_us <= drawn_us) {
      c.still.fetch_add(1, std::memory_order_relaxed);
      g_last_warped = false;
      record.outcome = Outcome::kStill;
      return;
    }
    // The camera then: the game's own, from the cameras it has given since (NVIDIA's Frame Warp turns to the camera
    // the game works out for its next frame); past the newest of them, that one turned by the mouse since. Through a
    // cut (reset, or a jump of more than 30 degrees) no camera after it.
    // [FrameWarp] GeneratedMouseOnly: a generated frame turned from its own camera by the mouse alone, not to the
    // game's newer cameras (a turn only, smaller: frame generation shows each frame some 30 ms after its camera, and
    // turned to the newer cameras the holes behind near things grew with it, RESIDENT EVIL requiem, 2026-12-15).
    const bool mouse_only = generated.count != 0 && g_generated_mouse.load(std::memory_order_relaxed);
    uint32_t k = generated.count != 0 ? id - 1 : id;
    math::Axes target = mouse_only ? drawn : generated.count != 0 ? before->camera : f->camera;
    math::Vec3 target_pos = mouse_only ? drawn_pos : generated.count != 0 ? place(before) : place(f);
    bool from_game = false, cut = false;
    double game_us = drawn_us;
    for (int guard_steps = 0; !mouse_only && guard_steps < 16; ++guard_steps) {
      const Frame* next = Find(k + 1);
      const Frame* hn = next != nullptr ? holder(k + 1) : nullptr;
      const Frame* now_frame = Find(k);
      if (next == nullptr || hn == nullptr || now_frame == nullptr) break;
      if (next->reset || (std::max)(math::AngleBetween(now_frame->camera.fwd, next->camera.fwd),
                                    math::AngleBetween(now_frame->camera.right, next->camera.right)) > 30 * math::kPi / 180) {
        cut = true;
        break;
      }
      const double at_k = double(holder(k)->us), at_next = double(hn->us);
      if (at_next >= target_us) {
        if (at_next > at_k && target_us > at_k) {
          target = math::Partway(now_frame->camera, next->camera, (target_us - at_k) / (at_next - at_k));
          target_pos = math::Between(place(now_frame), place(next), (target_us - at_k) / (at_next - at_k));
          from_game = true;
          game_us = target_us;
        } else {
          target = now_frame->camera;
          target_pos = place(now_frame);
          game_us = at_k;
        }
        break;
      }
      k += 1;
      target = next->camera;
      target_pos = place(next);
      game_us = at_next;
      from_game = true;
    }
    // The rest from the mouse, while what a count turns is known.
    double residual = 0;
    if (!from_game || game_us < target_us) {
      const Frame* hk = holder(k);
      int64_t ax = 0, ay = 0;
      // The counts the camera turned from held: the frame's, or (mouse only) the drawn camera's, between its two.
      bool counted = hk != nullptr && hk->counted;
      double from_x = counted ? double(hk->x) : 0, from_y = counted ? double(hk->y) : 0;
      if (mouse_only) {
        const Frame *ha = holder(id - 1), *hb = holder(id);
        counted = ha != nullptr && hb != nullptr && ha->counted && hb->counted;
        if (counted) {
          from_x = double(ha->x) + double(hb->x - ha->x) * t;
          from_y = double(ha->y) + double(hb->y - ha->y) * t;
        }
      }
      if (!cut && counted && g_lag >= 0 && g_mouse[g_lag][0].Trusted() &&
          input::CurrentMode() == input::Mode::kTaken && input::SumsAt(input::ArrivedBy(uint64_t(target_us), 0), ax, ay)) {
        double heading = (double(ax) - from_x) * g_mouse[g_lag][0].Usable();
        double pitch = (double(ay) - from_y) * g_mouse[g_lag][1].Usable();
        const double was = math::OrientationOf(target, g_up.Up()).pitch, limit = 89 * math::kPi / 180;
        pitch = std::clamp(was + pitch, -limit, limit) - was;
        if (third) {
          const double turn = std::hypot(heading, pitch), cap = kThirdMouseDegrees * math::kPi / 180;
          if (turn > cap) {
            heading *= cap / turn;
            pitch *= cap / turn;
          }
        }
        // Circling the point ahead, as the game's camera does (pos = pivot - d * fwd).
        const math::Vec3 pivot = math::Add(target_pos, math::Mul(target.fwd, g_orbit));
        target = math::Turned(target, g_up.Up(), heading, pitch);
        if (placed) target_pos = math::Sub(pivot, math::Mul(target.fwd, g_orbit));
        residual = target_us - (mouse_only ? drawn_us : (std::max)(game_us, double(hk->us)));
      }
    }
    // A cut before any newer camera: a generated frame's target was then the camera before it, behind the one it
    // shows (drawn lies between that one and the next), and it turned back by up to MaxDegrees while its neighbours
    // turned forward: 213 frames in 71 quick flicks of more than 30 degrees a real frame (Cyberpunk 2077, 2026-12-14).
    if (cut && !from_game) {
      target = drawn;
      target_pos = drawn_pos;
    }
    record.game_ms = (game_us - drawn_us) / 1000.0;
    record.mouse_ms = residual / 1000.0;
    if (from_game) c.from_game.fetch_add(1, std::memory_order_relaxed);
    // No more than [FrameWarp] MaxDegrees: beyond that the edges grow too wide.
    double size = (std::max)(math::AngleBetween(drawn.fwd, target.fwd), math::AngleBetween(drawn.right, target.right));
    if (size > most) {
      target = math::Partway(drawn, target, most / size);
      target_pos = math::Between(drawn_pos, target_pos, most / size);
      // The moment shown then: that part of the way (the overlay's latency).
      record.shown_us = drawn_us + (target_us - drawn_us) * most / size;
      size = most;
      g_degrees_held += 1;
    }
    // Still: hardly turned, and moved under a fiftieth of the near plane.
    const double moved = math::Length(math::Sub(target_pos, drawn_pos));
    if (size < 0.005 * math::kPi / 180 && (!placed || near_plane <= 0 || moved < near_plane / 50)) {
      c.still.fetch_add(1, std::memory_order_relaxed);
      g_last_warped = false;
      record.outcome = Outcome::kStill;
      return;
    }
    {
      const double deg = 180 / math::kPi;
      const math::Orientation od = math::OrientationOf(drawn, g_up.Up()), ot = math::OrientationOf(target, g_up.Up());
      const double heading = math::Wrapped(ot.heading - od.heading), pitch = ot.pitch - od.pitch;
      record.heading_deg = heading * deg;
      record.pitch_deg = pitch * deg;
      g_warp_sum_deg += size * deg;
      if (g_last_warped) g_jump_sum_deg += std::hypot(heading - g_last_heading, pitch - g_last_pitch) * deg;
      g_ahead_sum_ms += (target_us - drawn_us) / 1000.0;
      g_age_sum_ms += (double(now_us) - drawn_us) / 1000.0;
      g_warp_count += 1;
      g_last_heading = heading;
      g_last_pitch = pitch;
      g_last_warped = true;
    }
    const int sign = math::ForwardSign(f->proj.data());
    // The places from the drawn camera's, so the matrices stay small.
    const math::Vec3 to_target = math::Sub(target_pos, drawn_pos);
    const double target_at[3] = {to_target.x, to_target.y, to_target.z};
    in.drawn_view = math::WorldToView(drawn, sign);
    in.target_view = math::WorldToView(target, sign, placed ? target_at : nullptr);
    in.drawn_proj = in.target_proj = f->proj;
    // On a generated frame, the real frame it leads up to: its picture without the HUD for the edges (EdgeFix).
    if (generated.count != 0)
      if (const Copy* next = CopyFor(kHudless, id, false); next != nullptr && next->resource) {
        in.newer = next->resource.Get();
        const math::Vec3 to_newer = math::Sub(place(f), drawn_pos);
        const double newer_at[3] = {to_newer.x, to_newer.y, to_newer.z};
        in.newer_view = math::WorldToView(f->camera, sign, placed ? newer_at : nullptr);
        in.newer_proj = f->proj;
      }
    // The real frame before (on a generated frame, the one it leads away from): what a turn that stops or comes back
    // opens on the side the camera came from, and the scene behind what is near (EdgeFix, C and D).
    if (const Frame* was = Find(id - 1); was != nullptr && !f->reset)
      if (const Copy* last = CopyFor(kHudless, id - 1, false); last != nullptr && last->resource) {
        in.older = last->resource.Get();
        const math::Vec3 to_older = math::Sub(place(was), drawn_pos);
        const double older_at[3] = {to_older.x, to_older.y, to_older.z};
        in.older_view = math::WorldToView(was->camera, sign, placed ? older_at : nullptr);
        in.older_proj = was->proj;
      }
    in.fill_holes = g_holes.load(std::memory_order_relaxed);
    in.depth_inverted = f->inverted;
    const Copy* depth = CopyFor(kDepth, id, true);
    if (depth == nullptr) {
      c.no_depth.fetch_add(1, std::memory_order_relaxed);
      record.outcome = Outcome::kFailed;
      record.why = "no depth";
      return;
    }
    in.depth = depth->resource.Get();
    in.depth_w = depth->w;
    in.depth_h = depth->h;
    if (const Copy* was = CopyFor(kDepth, id - 1, false); was != nullptr && was->w == depth->w && was->h == depth->h) {
      if (generated.count != 0) in.depth_before = was->resource.Get();
      in.older_depth = was->resource.Get();
    }
    // A generated frame's newer frame is the one whose depth it has.
    if (in.newer != nullptr) in.newer_depth = in.depth;
    // The HUD stays where it is only on a frame the game drew itself, with both of its layers of that frame.
    in.backbuffer = reinterpret_cast<ID3D12Resource*>(swapchain->get_current_back_buffer().handle);
    // Without the game's HUD layer (Cyberpunk 2077 tags only the picture without it), the runtime finds the HUD
    // where the back buffer differs from that picture; a generated frame keeps the newest real frame's HUD.
    in.hold_near_m = g_hold_near_m.load(std::memory_order_relaxed);
    // [FrameWarp] ThirdPersonHold: in third person the player stays in place as the weapon does, what is as near as
    // the point the camera circles and a little past it (her hair, drawn without depth at its edges, came apart from
    // her: a halo, RESIDENT EVIL requiem, 2026-12-15). In the units of the game's positions, as the hold's distance.
    const bool third_now = g_third_on && g_positions.Agrees() && g_orbit > 0;
    if (third_now && Setting(kThirdPersonHold) != 0)
      in.hold_near_m = (std::max)(in.hold_near_m, float(g_orbit * kThirdHoldReach));
    // [FrameWarp] HoldMoving: what moves with the camera is held too, from the motion vectors of the depth's frame,
    // nearer than twice the hold's distance (in first person 1.5 m with HoldNearCm 75; in third person twice the
    // point circled): the scene far off that moves with the camera is the sky, whose motion games often leave at 0.
    // And by colour, from the depth's frame's picture without the HUD and the one before's: what stays on the screen
    // while the scene behind it moves (a sight's glow drawn without depth or motion, Cyberpunk 2077, 2026-12-15).
    const Frame* of = Find(depth->frame);
    if (of != nullptr && !of->reset) in.clip_to_prev = of->clip_to_prev;
    if (Setting(kHoldMoving) != 0 && in.hold_near_m > 0 && of != nullptr && !of->reset) {
      const Copy* motion = CopyFor(kMvec, depth->frame, false);
      g_mv_no_copy += motion == nullptr ? 1 : 0;
      g_mv_no_scale += motion != nullptr && (of->mvec_scale[0] == 0 || of->mvec_scale[1] == 0) ? 1 : 0;
      // In third person only: in first person the depth finds the weapon and the hands, and within twice the hold's
      // distance lies the floor at her feet, which the motion vectors held too (a band of floor kept still while
      // walking, Cyberpunk 2077, 2026-12-15). The sight's glow is found by colour.
      if (third_now && motion != nullptr && of->mvec_scale[0] != 0 && of->mvec_scale[1] != 0) {
        in.mvec = motion->resource.Get();
        in.mvec_w = motion->w;
        in.mvec_h = motion->h;
        in.mvec_scale[0] = of->mvec_scale[0];
        in.mvec_scale[1] = of->mvec_scale[1];
        in.camera_motion_included = of->camera_motion_included;
        g_moving_count += 1;
      }
      const Copy *now_colour = CopyFor(kHudless, depth->frame, false), *was_colour = CopyFor(kHudless, depth->frame - 1, false);
      if (now_colour != nullptr && was_colour != nullptr) {
        in.colour_now = now_colour->resource.Get();
        in.colour_was = was_colour->resource.Get();
      }
      // In third person twice the point circled whether ThirdPersonHold holds her or not (held to HoldNearCm's
      // 1.5 m, the player 1.5 to 2.5 m off was never looked for, RESIDENT EVIL requiem, 2026-12-15).
      in.hold_reach = third_now ? (std::max)(float(g_orbit * 2), in.hold_near_m * 2) : in.hold_near_m * 2;
      // The memory, in third person only, fades to half in kMemoryHalfS (a part not found again is let go), and is
      // forgotten through a cut. Kept whole while the camera did not turn, it gathered every place a swaying weapon
      // had been while walking straight; in first person, where the depth finds the weapon anyway, that trail held
      // the scene beside it still, and what was behind it vanished in the turn (Cyberpunk 2077, 2026-12-15).
      const double dt = g_memory_us != 0 ? (std::min)(0.1, double(now_us - g_memory_us) / 1e6) : 0.0;
      g_memory_us = now_us;
      in.memory_decay = third_now ? float(std::exp2(-dt / kMemoryHalfS)) : 0.0f;
    } else if (Setting(kHoldMoving) != 0 && in.hold_near_m > 0) {
      g_mv_no_frame += 1;
    }
    // [FrameWarp] Background: the scene behind what is held, kept from the frames before, for the depth's frame
    // (on a generated frame the newer real frame, whose camera is in.newer_view).
    if (g_background.load(std::memory_order_relaxed) && depth->frame == id && of != nullptr && !of->reset &&
        (generated.count == 0 || in.newer != nullptr))
      if (const Copy* scene = CopyFor(kHudless, depth->frame, false); scene != nullptr) {
        in.bg_scene = scene->resource.Get();
        in.bg_frame = depth->frame;
        in.bg_is_newer = generated.count != 0;
      }    in.hold_grow_px = uint32_t(std::clamp(Setting(kHoldGrowPx), 0, 64));
    in.viewmodel_layer = g_viewmodel.load(std::memory_order_relaxed);
    in.debug = Setting(kDebug) != 0;
    if (g_keep_hud.load(std::memory_order_relaxed) && in.backbuffer != nullptr) {
      const D3D12_RESOURCE_DESC bd = in.backbuffer->GetDesc();
      const auto fits = [&](const Copy* x) { return x != nullptr && x->w == bd.Width && x->h == bd.Height; };
      // The game tags its picture without the HUD: the HUD is kept, or the frame is not warped (a lone frame whose
      // HUD jumped with the scene, then back, showed in a recording, 2026-12-13).
      in.hud_required = fits(CopyFor(kHudless, id, true));
      if (generated.count == 0) {
        const Copy *hudless = CopyFor(kHudless, id, false), *hud = CopyFor(kUi, id, false);
        if (fits(hudless) && fits(hud)) {
          in.hudless = hudless->resource.Get();
          in.ui = hud->resource.Get();
          c.hud.fetch_add(1, std::memory_order_relaxed);
        } else if (fits(hudless)) {
          in.scene = hudless->resource.Get();
        } else {
          // Not this frame's: the newest one found, with the newest picture without the HUD under it.
          const Copy* last = CopyFor(kHudless, id, true);
          if (fits(last)) in.last_scene = last->resource.Get();
        }
      } else {
        // XMX's picture of this generated frame without the HUD: the HUD found exactly, as on a real frame. Else the
        // newest one found, over the generated picture (which leaves a faint copy of the HUD beside it).
        const Copy* own = generated.hudless;
        if (own != nullptr && own->tick != 0 && own->resource && own->w == bd.Width && own->h == bd.Height) {
          in.scene = own->resource.Get();
          c.hud_generated.fetch_add(1, std::memory_order_relaxed);
        } else {
          in.last_hud = true;
          // The newest real frame's picture without the HUD, for the scene under the generated frame's HUD.
          const Copy* last = CopyFor(kHudless, id, true);
          if (last != nullptr && last->w == bd.Width && last->h == bd.Height) in.last_scene = last->resource.Get();
          // The game's own HUD layer, the newest: kept exactly (RESIDENT EVIL requiem tags one).
          if (const Copy* layer = CopyFor(kUi, id, true); fits(layer)) in.last_ui = layer->resource.Get();
        }
      }
    }
  }
  auto* native = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
  if (g_queue.Get() != native) g_queue = native;
  // Once: whether the queue's device is the one ReShade knows (a wrapper in between would not be the driver's).
  static std::once_flag said;
  std::call_once(said, [&] {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    native->GetDevice(IID_PPV_ARGS(&device));
    const auto known = reinterpret_cast<ID3D12Device*>(queue->get_device()->get_native());
    char text[192];
    std::snprintf(text, sizeof(text), "mfgunlock: Frame Warp: queue %p, its device %p, ReShade's device %p (%s).",
                  static_cast<void*>(native), static_cast<void*>(device.Get()), static_cast<void*>(known),
                  device.Get() == known ? "the same" : "different");
    reshade::log::message(reshade::log::level::info, text);
  });
  if (g_faulted.load()) return;
  if (GuardedWarp(native, in) > 0) {
    c.warped.fetch_add(1, std::memory_order_relaxed);
    record.outcome = Outcome::kWarped;
  } else {
    c.refused.fetch_add(1, std::memory_order_relaxed);
    record.outcome = Outcome::kFailed;
    record.why = "the runtime's host refused it (busy, or no HUD to keep)";
  }
}

inline void OnDestroySwapchain(reshade::api::swapchain*, bool resize) {
  using namespace internal;
  if (g_queue && !g_faulted.load()) g_host.Release(g_queue.Get());
  if (resize) return;
  g_queue.Reset();
  std::lock_guard guard(g_lock);
  for (auto& kind : g_copies)
    for (Copy& copy : kind) copy = Copy{};
  g_retired.clear();
}

// Before the game's Streamline shuts down (framecount.hpp), or the device goes.
inline void ShutDownRuntime() {
  using namespace internal;
  if (g_faulted.load()) return;
  g_host.Shutdown(g_queue.Get());
}
inline void OnDestroyDevice(reshade::api::device* device) {
  if (device != nullptr && device->get_api() == reshade::api::device_api::d3d12) ShutDownRuntime();
}

inline void Register() {
  using namespace internal;
  if (!Enabled()) return;  // read at load: the hooks below go in only for it
  namespace fc = mfgunlock::framecount::internal;
  fc::g_framewarp_wanted.store(true, std::memory_order_relaxed);
  fc::g_framewarp_constants.store(&OnConstants, std::memory_order_release);
  fc::g_framewarp_tags.store(&OnTags, std::memory_order_release);
  fc::g_framewarp_marker.store(&OnMarker, std::memory_order_release);
  g_framewarp_fg_evaluated.store(&OnFrameGeneration, std::memory_order_release);
  mfgunlock::xmx::generator::g_generated_hudless.store(&OnGeneratedHudless, std::memory_order_release);
  fc::g_framewarp_sl_shutdown.store(&ShutDownRuntime, std::memory_order_release);
  reshade::register_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
  // After DLSS 5's (registered first), so the warp turns the frame NR made.
  reshade::register_event<reshade::addon_event::present>(&OnPresent);
  reshade::register_event<reshade::addon_event::destroy_swapchain>(&OnDestroySwapchain);
  reshade::log::message(reshade::log::level::info,
                        "mfgunlock: Frame Warp on: the game's camera, depth and HUD from its Streamline calls, the "
                        "mouse through MFG Unlock's window.");
}
inline void Unregister() {
  using namespace internal;
  namespace fc = mfgunlock::framecount::internal;
  fc::g_framewarp_constants.store(nullptr, std::memory_order_release);
  fc::g_framewarp_tags.store(nullptr, std::memory_order_release);
  fc::g_framewarp_marker.store(nullptr, std::memory_order_release);
  g_framewarp_fg_evaluated.store(nullptr, std::memory_order_release);
  mfgunlock::xmx::generator::g_generated_hudless.store(nullptr, std::memory_order_release);
  fc::g_framewarp_sl_shutdown.store(nullptr, std::memory_order_release);
  reshade::unregister_event<reshade::addon_event::destroy_device>(&OnDestroyDevice);
  reshade::unregister_event<reshade::addon_event::present>(&OnPresent);
  reshade::unregister_event<reshade::addon_event::destroy_swapchain>(&OnDestroySwapchain);
}

// ---- The support report and the panel.
namespace internal {
enum class Status { kOff, kNotD3d12, kNoRuntime, kUnsigned, kNoShim, kFailed, kNoCamera, kNoMouse, kLearning, kRunning };
inline Status CurrentStatus() {
  if (!Enabled()) return Status::kOff;
  if (!g_d3d12.load(std::memory_order_relaxed)) return Status::kNotD3d12;
  switch (g_host.state()) {
    case runtime::State::kNoRuntime: return Status::kNoRuntime;
    case runtime::State::kUnsigned: return Status::kUnsigned;
    case runtime::State::kNoShim: return Status::kNoShim;
    case runtime::State::kRefused:
    case runtime::State::kFailed: return Status::kFailed;
    default: break;
  }
  if (GetTickCount64() - g_constants_tick.load(std::memory_order_relaxed) > 2000) return Status::kNoCamera;
  if (input::CurrentMode() == input::Mode::kNone) return Status::kNoMouse;
  std::lock_guard guard(g_lock);
  if (!g_up.Known() || !g_check.Agrees() || g_lag < 0 || !g_mouse[g_lag][0].Trusted()) return Status::kLearning;
  return Status::kRunning;
}
// How far the learning has come, 0 to 100: the camera's, and the mouse's.
inline void Learned(int& camera, int& mouse) {
  std::lock_guard guard(g_lock);
  camera = g_up.Known() ? (std::min)(100, g_check.Score() * 100 / math::PrevClipCheck::kOn) : 0;
  const int trust = (std::max)(g_mouse[0][0].Trust(), g_mouse[1][0].Trust());
  mouse = (std::min)(100, trust * 100 / math::MouseAxis::kTrustOn);
}
}  // namespace internal

inline std::string Describe() {
  using namespace internal;
  static const char* kNames[] = {"off", "not Direct3D 12", "no runtime", "unsigned runtime refused", "shim missing",
                                 "failed", "no camera from the game's Streamline", "mouse not seen", "learning", "running"};
  const Status s = CurrentStatus();
  std::string text = kNames[static_cast<int>(s)];
  if (!g_host.path().empty()) {
    char path[MAX_PATH]{};
    std::snprintf(path, sizeof(path), "%ls", g_host.path().c_str());
    text += std::string("; runtime ") + path;
    if (!g_host.version().empty()) text += ", version " + g_host.version();
  }
  if (!g_host.why().empty()) text += "; " + g_host.why();
  int camera = 0, mouse = 0;
  Learned(camera, mouse);
  char t[192];
  std::snprintf(t, sizeof(t), "; camera %d%%, mouse %d%%, lag %d, input %s, warps %llu", camera, mouse, g_lag,
                input::Taken() ? "taken" : input::CurrentMode() == input::Mode::kReadOnly ? "read-only" : "none",
                (unsigned long long)g_host.warps());
  text += t;
  if (const std::string asked = g_host.Asked(); !asked.empty()) text += "; runtime asked for " + asked;
  return text;
}

// The Latency page's Frame Warp section.
inline void DrawSection() {
  using namespace internal;
  if (!ui::SectionHeader(T(Str::kFrameWarpSection_w1), Enabled())) return;
  ui::Card card("##framewarp_card");
  adv::DrawOption(adv::kFrameWarp[kEnabled]);
  const bool restart = adv::Changed();  // Enabled is read at load; the other two are live
  const Status s = CurrentStatus();
  std::string text;
  ImVec4 color = ui::Warning;
  switch (s) {
    case Status::kOff: text = T(Str::kFrameWarpStateOff_w8); color = ui::Muted; break;
    case Status::kNotD3d12: text = T(Str::kFrameWarpStateNotD3d12_w9); break;
    case Status::kNoRuntime: text = T(Str::kFrameWarpStateNoRuntime_w10); break;
    case Status::kUnsigned: text = T(Str::kFrameWarpStateUnsigned_w11); break;
    case Status::kNoShim: text = T(Str::kFrameWarpStateNoShim_w12); break;
    case Status::kFailed: {
      char line[512];
      std::snprintf(line, sizeof(line), T(Str::kFrameWarpStateFailed_w13), g_host.why().c_str());
      text = line;
      break;
    }
    case Status::kNoCamera: text = T(Str::kFrameWarpStateNoCamera_w14); break;
    case Status::kNoMouse: text = T(Str::kFrameWarpStateNoMouse_w15); break;
    case Status::kLearning: {
      int camera = 0, mouse = 0;
      Learned(camera, mouse);
      char line[256];
      std::snprintf(line, sizeof(line), T(Str::kFrameWarpStateLearning_w16), camera, mouse);
      text = line;
      color = ui::Accent;
      break;
    }
    case Status::kRunning: {
      char line[256];
      std::snprintf(line, sizeof(line), T(Str::kFrameWarpStateRunning_w17), (unsigned long long)g_host.warps());
      text = line;
      color = ui::Accent;
      break;
    }
  }
  ui::StatusChip(text.c_str(), color);
  adv::DrawOption(adv::kFrameWarp[kMaxDegrees]);
  adv::DrawOption(adv::kFrameWarp[kMaxLeadMs]);
  adv::DrawOption(adv::kFrameWarp[kKeepHud]);
  adv::DrawOption(adv::kFrameWarp[kHoldGrowPx]);
  adv::DrawOption(adv::kFrameWarp[kThirdPersonHold]);
  adv::DrawOption(adv::kFrameWarp[kHoldMoving]);
  adv::DrawOption(adv::kFrameWarp[kDebug]);
  adv::Changed() = restart;
  adv::Result();
}

}  // namespace framewarp
