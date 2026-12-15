// SPDX-License-Identifier: MIT
#pragma once
// 1.13.0 (Frame Warp): the arithmetic of the warp, with nothing of D3D12 or the game in it (tests/frame_warp_tests.cpp).
//
// Frame Warp turns each frame the display gets to where the mouse points by then, with NVIDIA's Reflex 2 Frame
// Warp runtime (frame_warp_runtime.hpp). What the runtime needs from here is two cameras: the one the picture was
// drawn with (the game's, from slSetConstants) and the one to warp to (that camera turned by the mouse since).
// Nothing here is particular to a game:
//
// - Which way is up in the game's world is learned from its cameras. A camera that does not roll keeps its right
//   axis level, so every right axis the game draws with lies in one plane, and up is that plane's normal: the
//   direction in which the right axes spread least (WorldUp). It is snapped to a world axis when one is that close.
// - How far a mouse count turns the camera, sideways and up and down, is measured from the game's own cameras
//   against the counts the game read between them (MouseAxis): the median of the last frames' ratios, trusted
//   while it keeps foretelling the game's next camera. Calibrated this way, the game's sensitivity, its field of
//   view and its look code are all in the number.
// - Whether the game's view space looks down +z or -z is read from its projection, and the cameras built here are
//   checked against the game's own clipToPrevClip (PrevClipCheck): the warp runs only while they agree.
//
// The measuring follows chasmlol's reflex2-framewarp-reshade (MIT), src/framewarp.cpp, "How far a mouse count turns
// the camera, measured", without its Cyberpunk 2077 parts (its world is Z-up there; here up is learned).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace mfgunlock::framewarp::math {

inline constexpr double kPi = 3.14159265358979323846;

struct Vec3 {
  double x = 0, y = 0, z = 0;
};
inline Vec3 Add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 Sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 Mul(Vec3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline double Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 Cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double Length(Vec3 a) { return std::sqrt(Dot(a, a)); }
inline Vec3 Unit(Vec3 a) {
  const double l = Length(a);
  return l > 0 ? Mul(a, 1.0 / l) : a;
}
inline Vec3 FromFloats(const float* v) { return {v[0], v[1], v[2]}; }
inline double AngleBetween(Vec3 a, Vec3 b) { return std::acos(std::clamp(Dot(Unit(a), Unit(b)), -1.0, 1.0)); }
inline double Wrapped(double angle) {
  while (angle > kPi) angle -= 2 * kPi;
  while (angle < -kPi) angle += 2 * kPi;
  return angle;
}

// A camera's three directions in the game's world.
struct Axes {
  Vec3 right, up, fwd;
};
// Unit and at right angles to each other within 1%: a camera, and not something else in its place.
inline bool Sound(const Axes& a) {
  const auto unit = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
                                        std::fabs(Length(v) - 1) < 0.01; };
  return unit(a.right) && unit(a.up) && unit(a.fwd) && std::fabs(Dot(a.right, a.up)) < 0.01 &&
         std::fabs(Dot(a.right, a.fwd)) < 0.01 && std::fabs(Dot(a.up, a.fwd)) < 0.01;
}
// `t` of the way from camera `a` to camera `b`, which are not far apart (a generated frame's camera).
inline Axes Partway(const Axes& a, const Axes& b, double t) {
  const auto mix = [&](Vec3 u, Vec3 v) { return Add(Mul(u, 1 - t), Mul(v, t)); };
  const auto less = [](Vec3 v, Vec3 along) { return Sub(v, Mul(along, Dot(v, along))); };
  Axes m;
  m.fwd = Unit(mix(a.fwd, b.fwd));
  m.right = Unit(less(mix(a.right, b.right), m.fwd));
  m.up = Unit(less(less(mix(a.up, b.up), m.fwd), m.right));
  return m;
}
inline Vec3 Between(Vec3 a, Vec3 b, double t) { return Add(Mul(a, 1 - t), Mul(b, t)); }
// `v` turned by `angle` radians about the unit axis `k` (right-handed, as the cross product).
inline Vec3 Rotated(Vec3 v, Vec3 k, double angle) {
  const double c = std::cos(angle), s = std::sin(angle);
  return Add(Add(Mul(v, c), Mul(Cross(k, v), s)), Mul(k, Dot(k, v) * (1 - c)));
}

// --- Which way is up ---------------------------------------------------------------------------------------------

// The symmetric 3x3 `m`'s eigenvalues (ascending) and their unit eigenvectors (Jacobi rotations).
inline void Eigen(const double (&in)[3][3], double (&values)[3], Vec3 (&vectors)[3]) {
  double a[3][3], v[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
  std::memcpy(a, in, sizeof(a));
  for (int sweep = 0; sweep < 32; ++sweep) {
    const double off = a[0][1] * a[0][1] + a[0][2] * a[0][2] + a[1][2] * a[1][2];
    if (off < 1e-24) break;
    for (int p = 0; p < 2; ++p)
      for (int q = p + 1; q < 3; ++q) {
        if (std::fabs(a[p][q]) < 1e-30) continue;
        const double theta = (a[q][q] - a[p][p]) / (2 * a[p][q]);
        const double t = (theta >= 0 ? 1.0 : -1.0) / (std::fabs(theta) + std::sqrt(theta * theta + 1));
        const double c = 1 / std::sqrt(t * t + 1), s = t * c;
        for (int k = 0; k < 3; ++k) {
          const double akp = a[k][p], akq = a[k][q];
          a[k][p] = c * akp - s * akq;
          a[k][q] = s * akp + c * akq;
        }
        for (int k = 0; k < 3; ++k) {
          const double apk = a[p][k], aqk = a[q][k];
          a[p][k] = c * apk - s * aqk;
          a[q][k] = s * apk + c * aqk;
        }
        for (int k = 0; k < 3; ++k) {
          const double vkp = v[k][p], vkq = v[k][q];
          v[k][p] = c * vkp - s * vkq;
          v[k][q] = s * vkp + c * vkq;
        }
      }
  }
  int order[3] = {0, 1, 2};
  std::sort(order, order + 3, [&](int i, int j) { return a[i][i] < a[j][j]; });
  for (int i = 0; i < 3; ++i) {
    values[i] = a[order[i]][order[i]];
    vectors[i] = Unit({v[0][order[i]], v[1][order[i]], v[2][order[i]]});
  }
}

class WorldUp {
 public:
  // Up is known once the right axes span a plane: they have turned by `kSpreadDegrees` or more about it, and
  // lie within it to `kFlat` of their spread.
  static constexpr double kSpreadDegrees = 6.0;
  static constexpr double kFlat = 0.02;
  static constexpr double kSnapDegrees = 3.0;
  static constexpr int kSamples = 24;

  void Observe(const Axes& camera) {
    if (!Sound(camera)) return;
    const Vec3 r = camera.right;
    const double v[3] = {r.x, r.y, r.z};
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) sum_[i][j] += v[i] * v[j];
    up_sum_ = Add(up_sum_, camera.up);
    ++samples_;
    if (samples_ < kSamples || (samples_ % 8) != 0) return;
    double values[3];
    Vec3 vectors[3];
    Eigen(sum_, values, vectors);
    const double total = values[0] + values[1] + values[2];
    if (total <= 0) return;
    // values[2]: along the mean right axis; values[1]: how far it turned in the plane; values[0]: out of it.
    const double spread = std::sin(kSpreadDegrees * kPi / 180.0 / 2);
    if (values[1] / total < spread * spread / 2 || values[0] > kFlat * values[1]) return;
    Vec3 up = vectors[0];
    if (Dot(up, up_sum_) < 0) up = Mul(up, -1);
    // A world axis, when one is this close: most games have one straight up.
    const Vec3 cardinal[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const Vec3& c : cardinal)
      if (AngleBetween(up, c) < kSnapDegrees * kPi / 180.0) up = c;
    if (known_ && AngleBetween(up, up_) > 10 * kPi / 180.0) changes_++;
    up_ = up;
    known_ = true;
  }
  bool Known() const { return known_; }
  Vec3 Up() const { return up_; }
  int Changes() const { return changes_; }
  void Reset() { *this = WorldUp{}; }

 private:
  double sum_[3][3] = {};
  Vec3 up_sum_{}, up_{0, 0, 1};
  int samples_ = 0, changes_ = 0;
  bool known_ = false;
};

// Heading (about `up`, from a fixed direction across it) and pitch (up from level) of a camera, radians. The
// heading is read from the right axis, which stays level whatever the pitch.
struct Orientation {
  double heading = 0, pitch = 0;
};
inline Orientation OrientationOf(const Axes& camera, Vec3 up) {
  const Vec3 seed = std::fabs(up.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
  const Vec3 e1 = Unit(Sub(seed, Mul(up, Dot(seed, up)))), e2 = Cross(up, e1);
  return {std::atan2(Dot(camera.right, e2), Dot(camera.right, e1)),
          std::asin(std::clamp(Dot(camera.fwd, up), -1.0, 1.0))};
}
// The camera turned by `heading` about the world's up, then by `pitch` about its own right (up from level). A
// heading turn adds to OrientationOf's heading; a pitch turn to its pitch.
inline Axes Turned(const Axes& a, Vec3 up, double heading, double pitch) {
  const Axes h{Rotated(a.right, up, heading), Rotated(a.up, up, heading), Rotated(a.fwd, up, heading)};
  const double c = std::cos(pitch), s = std::sin(pitch);
  // The forward axis tips towards the camera's up (which has a part along the world's up while it is level).
  return {h.right, Sub(Mul(h.up, c), Mul(h.fwd, s)), Add(Mul(h.fwd, c), Mul(h.up, s))};
}

// --- How far a mouse count turns the camera ----------------------------------------------------------------------

// One axis: 0 the heading from the mouse's x, 1 the pitch from its y.
class MouseAxis {
 public:
  static constexpr int kTrustMost = 24, kTrustOn = 12, kTrustCut = 6;
  // The game also turns the camera a little by itself (head bob, recoil): a frame off by no more than this is not
  // held against the measure unless the last frames, fitted together, disagree with it (see Observe).
  static constexpr double kSway = 0.0087;

  // The camera turned by `angle` radians between two frames while the game read `counts` of the mouse.
  void Observe(double counts, double angle) {
    if (!std::isfinite(angle)) return;
    if (counts == 0) {
      // Turned by something else (a cut scene, a pad, a vehicle): not the mouse's to foretell.
      if (std::fabs(angle) > 0.01) trust_ = std::max(0, trust_ - kTrustCut);
      return;
    }
    if (known_) Judge(counts, angle);
    if (std::fabs(counts) < 6 || std::fabs(counts) > 4000) return;
    window_[next_] = angle / counts;
    next_ = (next_ + 1) % kWindow;
    count_ = std::min(kWindow, count_ + 1);
    if (count_ < 8) return;
    double sorted[kWindow];
    std::copy(window_, window_ + count_, sorted);
    std::sort(sorted, sorted + count_);
    const double middle = sorted[count_ / 2];
    int agree = 0;
    for (int i = 0; i < count_; ++i) agree += std::fabs(sorted[i] - middle) <= 0.15 * std::fabs(middle) ? 1 : 0;
    // (A middle of nothing: the mouse moves something that is not the camera, a menu's pointer.)
    if (std::fabs(middle) > 2e-5 && agree * 10 >= count_ * 6) {
      per_count_ = middle;
      known_ = true;
    }
  }
  bool Known() const { return known_; }
  bool Trusted() const { return known_ && trust_ >= kTrustOn; }
  int Trust() const { return trust_; }
  double PerCount() const { return per_count_; }
  // Radians a count, while trusted; 0 otherwise.
  double Usable() const { return Trusted() ? per_count_ : 0.0; }
  uint64_t Told() const { return told_; }
  uint64_t Missed() const { return missed_; }
  void Reset() { *this = MouseAxis{}; }

 private:
  static constexpr int kWindow = 15, kKept = 32;
  void Judge(double counts, double angle) {
    const double told = per_count_ * counts, off = std::fabs(angle - told);
    const double within = 1.5 * std::fabs(per_count_) + 0.1 * std::fabs(told);
    said_[said_next_] = counts;
    did_[said_next_] = angle;
    said_next_ = (said_next_ + 1) % kKept;
    said_count_ = std::min(kKept, said_count_ + 1);
    int verdict = off <= within ? 1 : -1;  // 1 foretold, -1 not, 0 left open
    if (verdict < 0 && std::fabs(angle) < 1e-5) {
      said_count_ = said_next_ = 0;  // the camera stood still: nothing before says what the mouse moves now
    } else if (verdict < 0 && off <= within + kSway) {
      verdict = 0;
      if (said_count_ >= 8) {
        // The last frames fitted together: the camera turned by `fit` times what the counts foretell.
        double both = 0, square = 0;
        for (int i = 0; i < said_count_; ++i) {
          const double t = per_count_ * said_[i];
          both += t * did_[i];
          square += t * t;
        }
        const double fit = square > 0 ? both / square : 1;
        double left = 0;
        for (int i = 0; i < said_count_; ++i) {
          const double rest = did_[i] - fit * per_count_ * said_[i];
          left += rest * rest;
        }
        const double unsure = square > 0 ? std::sqrt(left / ((said_count_ - 1) * square)) : 0;
        if (std::fabs(fit - 1) > std::max(0.15, 3.5 * unsure)) verdict = -1;
      }
    }
    if (verdict > 0) trust_ = std::min(kTrustMost, trust_ + 1);
    if (verdict < 0) trust_ = std::max(0, trust_ - kTrustCut);
    told_++;
    missed_ += verdict < 0 ? 1 : 0;
  }
  double per_count_ = 0;
  bool known_ = false;
  double window_[kWindow] = {};
  int count_ = 0, next_ = 0, trust_ = 0;
  double said_[kKept] = {}, did_[kKept] = {};
  int said_count_ = 0, said_next_ = 0;
  uint64_t told_ = 0, missed_ = 0;
};

// --- Matrices ----------------------------------------------------------------------------------------------------
//
// Row-major, row-vector (clip = world * WorldToView * ViewToClip), as Streamline and the runtime take them.

using Mat4 = std::array<float, 16>;

inline Mat4 Multiply(const float* a, const float* b) {
  Mat4 r{};
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += double(a[i * 4 + k]) * b[k * 4 + j];
      r[i * 4 + j] = float(s);
    }
  return r;
}
inline bool Invert(const float* m, Mat4& out) {
  double a[4][8];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
  for (int c = 0; c < 4; ++c) {
    int p = c;
    for (int r = c + 1; r < 4; ++r)
      if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
    if (!(std::fabs(a[p][c]) > 1e-30)) return false;
    if (p != c)
      for (int j = 0; j < 8; ++j) std::swap(a[p][j], a[c][j]);
    const double d = a[c][c];
    for (int j = 0; j < 8; ++j) a[c][j] /= d;
    for (int r = 0; r < 4; ++r)
      if (r != c) {
        const double f = a[r][c];
        if (f != 0)
          for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
      }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[i * 4 + j] = float(a[i][j + 4]);
  return true;
}
inline void Transform(const double in[4], const float* m, double out[4]) {
  for (int k = 0; k < 4; ++k) out[k] = in[0] * m[k] + in[1] * m[4 + k] + in[2] * m[8 + k] + in[3] * m[12 + k];
}

// +1 when the game's projection takes w from +z (view space looks down +z, left-handed), -1 from -z.
inline int ForwardSign(const float* view_to_clip) { return view_to_clip[11] < 0 ? -1 : 1; }

// World to view for a camera standing at `at` (null: at the world's origin; the warp turns and does not move, so
// both cameras may stand there): columns its right, its up and its forward times `forward_sign`.
inline Mat4 WorldToView(const Axes& a, int forward_sign, const double* at = nullptr) {
  const Vec3 f = Mul(a.fwd, forward_sign);
  Mat4 m = {float(a.right.x), float(a.up.x), float(f.x), 0, float(a.right.y), float(a.up.y), float(f.y), 0,
            float(a.right.z), float(a.up.z), float(f.z), 0, 0, 0, 0, 1};
  if (at != nullptr) {
    const Vec3 p{at[0], at[1], at[2]};
    m[12] = float(-Dot(p, a.right));
    m[13] = float(-Dot(p, a.up));
    m[14] = float(-Dot(p, f));
  }
  return m;
}

// Latewarp.MatrixBuffer, which the card reads when it runs the warp: [0..15] the target camera's clip to the
// rendered camera's clip, [16..31] the inverse. False when a matrix cannot be inverted.
inline bool MatrixBuffer(const float* target_view, const float* target_proj, const float* drawn_view,
                         const float* drawn_proj, float out[32]) {
  const Mat4 vp_target = Multiply(target_view, target_proj), vp_drawn = Multiply(drawn_view, drawn_proj);
  Mat4 inverse_target{}, m{}, inverse_m{};
  if (!Invert(vp_target.data(), inverse_target)) return false;
  m = Multiply(inverse_target.data(), vp_drawn.data());
  if (!Invert(m.data(), inverse_m)) return false;
  std::memcpy(out, m.data(), 64);
  std::memcpy(out + 16, inverse_m.data(), 64);
  for (int i = 0; i < 32; ++i)
    if (!std::isfinite(out[i])) return false;
  return true;
}

// How far apart (in pixels of a picture 2560 wide) the game's own clipToPrevClip and the one built here from two
// cameras put four far points of the picture: a check of the forward sign and of everything else the warp builds.
// Far points, so where the cameras stand hardly counts; the largest of the four. Negative when it cannot be told.
// 1.13.0: with where the cameras stood (`moved`, the before camera's place less the newer one's) and at `distance`,
// the same at nearer points, where that counts.
inline double PrevClipMismatch(const Axes& now, const float* proj_now, const Axes& before, const float* proj_before,
                               const float* game_clip_to_prev_clip, int forward_sign, const Vec3* moved = nullptr,
                               double distance = 500.0) {
  const double at[3] = {moved ? moved->x : 0.0, moved ? moved->y : 0.0, moved ? moved->z : 0.0};
  const Mat4 view_now = WorldToView(now, forward_sign), view_before = WorldToView(before, forward_sign, moved ? at : nullptr);
  const Mat4 vp_now = Multiply(view_now.data(), proj_now), vp_before = Multiply(view_before.data(), proj_before);
  Mat4 inverse_now{};
  if (!Invert(vp_now.data(), inverse_now)) return -1;
  const Mat4 ours = Multiply(inverse_now.data(), vp_before.data());
  double worst = 0;
  for (int n = 0; n < 4; ++n) {
    // A point 500 m ahead (or `distance`), at (+-0.6, +-0.6) of the screen: its clip position from the game's projection.
    const double d = distance;
    const double view[4] = {(n & 1 ? 0.6 : -0.6) * d / (proj_now[0] != 0 ? proj_now[0] : 1),
                            (n & 2 ? 0.6 : -0.6) * d / (proj_now[5] != 0 ? proj_now[5] : 1), forward_sign * d, 1};
    double clip[4];
    Transform(view, proj_now, clip);
    double a[4], b[4];
    Transform(clip, game_clip_to_prev_clip, a);
    Transform(clip, ours.data(), b);
    if (!(std::fabs(a[3]) > 1e-9) || !(std::fabs(b[3]) > 1e-9)) return -1;
    const double dx = (a[0] / a[3] - b[0] / b[3]) * 1280.0, dy = (a[1] / a[3] - b[1] / b[3]) * 1280.0;
    const double off = std::hypot(dx, dy);
    if (!std::isfinite(off)) return -1;
    worst = std::max(worst, off);
  }
  return worst;
}

// The score that lets the warp run: a frame in agreement raises it by one, one out of it lowers it by four
// (0 to 60; the warp runs from 30). `forward_sign` is the one that agrees.
class PrevClipCheck {
 public:
  static constexpr int kOn = 30, kMost = 60;
  // Two consecutive frames that turned by `turn` radians; only a turn of at least a fifth of a degree says much.
  void Observe(const Axes& now, const float* proj_now, const Axes& before, const float* proj_before,
               const float* game_clip_to_prev_clip, double turn) {
    if (turn < 0.2 * kPi / 180.0 || turn > 20 * kPi / 180.0) return;
    const int sign = ForwardSign(proj_now);
    const double off = PrevClipMismatch(now, proj_now, before, proj_before, game_clip_to_prev_clip, sign);
    if (off < 0) return;
    // Half a degree's worth of the turn, at least 3 pixels: within that, in agreement.
    const double allowed = std::max(3.0, 0.15 * turn * 180.0 / kPi * 1280.0 / 45.0);
    score_ = std::clamp(score_ + (off <= allowed ? 1 : -4), 0, kMost);
    last_off_ = off;
    checked_++;
  }
  bool Agrees() const { return score_ >= kOn; }
  int Score() const { return score_; }
  double LastOff() const { return last_off_; }
  uint64_t Checked() const { return checked_; }
  void Reset() { *this = PrevClipCheck{}; }

 private:
  int score_ = 0;
  double last_off_ = 0;
  uint64_t checked_ = 0;
};

// How far ahead a projection's near plane is, in the game's units: where its depth meets 0 or 1, whichever comes
// first (reversed or not, finite or not). Negative when it cannot be told.
inline double NearPlane(const float* proj, int forward_sign) {
  // Row vectors: depth = (z P10 + P14) / (z P11 + P15), z = forward_sign * d.
  const double p10 = proj[10], p11 = proj[11], p14 = proj[14], p15 = proj[15];
  double best = -1;
  const auto take = [&](double z) {
    const double d = z * forward_sign;
    if (std::isfinite(d) && d > 0 && (best < 0 || d < best)) best = d;
  };
  if (std::fabs(p10) > 1e-12) take(-p14 / p10);
  if (std::fabs(p10 - p11) > 1e-12) take((p15 - p14) / (p10 - p11));
  return best;
}

// 1.13.0: whether the game's camera positions are where its cameras stood. A camera that circles the player
// (Crimson Desert, 2026-12-14) moves as it turns, and a warp that only turned slid the player across the picture.
// Built with them, the game's clipToPrevClip must agree at near points (fifty near planes ahead) clearly better
// than without; frames whose moving shifts those points by under 2 pixels say nothing.
class PositionCheck {
 public:
  static constexpr int kOn = 30, kMost = 60;
  void Observe(double with, double without) {
    if (with < 0 || without < 2.0) return;
    score_ = std::clamp(score_ + (with <= 0.5 * without ? 1 : -4), 0, kMost);
    last_with_ = with;
    last_without_ = without;
  }
  bool Agrees() const { return score_ >= kOn; }
  int Score() const { return score_; }
  double LastWith() const { return last_with_; }
  double LastWithout() const { return last_without_; }
  void Reset() { *this = PositionCheck{}; }

 private:
  int score_ = 0;
  double last_with_ = 0, last_without_ = 0;
};

}  // namespace mfgunlock::framewarp::math
