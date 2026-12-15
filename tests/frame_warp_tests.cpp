// SPDX-License-Identifier: MIT
// 1.13.0 (Frame Warp): the warp's arithmetic (frame_warp_math.hpp) on made-up cameras of games whose worlds point
// up along different axes and whose view spaces look down +z or -z.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>

#include "../src/addons/mfgunlock/frame_warp_math.hpp"

namespace m = mfgunlock::framewarp::math;

namespace {
int g_failed = 0;
void Expect(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAIL %s\n", what);
    ++g_failed;
  }
}
bool Near(double a, double b, double tolerance) { return std::fabs(a - b) <= tolerance; }
double Deg(double d) { return d * m::kPi / 180.0; }

// A level camera in a world whose up is `up` and whose heading 0 points along `north`, turned to `heading` and
// `pitch` (radians), built the way a game would.
m::Axes Camera(m::Vec3 up, m::Vec3 north, double heading, double pitch, bool left_handed) {
  const m::Vec3 east = left_handed ? m::Cross(up, north) : m::Cross(north, up);
  m::Vec3 fwd = m::Add(m::Mul(north, std::cos(heading)), m::Mul(east, std::sin(heading)));
  fwd = m::Unit(m::Add(m::Mul(fwd, std::cos(pitch)), m::Mul(up, std::sin(pitch))));
  m::Vec3 right = m::Unit(left_handed ? m::Cross(up, fwd) : m::Cross(fwd, up));
  m::Vec3 cam_up = left_handed ? m::Cross(fwd, right) : m::Cross(right, fwd);
  return {right, m::Unit(cam_up), fwd};
}

void WorldUpIsLearned() {
  const struct {
    m::Vec3 up, north;
    bool lh;
    const char* name;
  } worlds[] = {{{0, 1, 0}, {0, 0, 1}, true, "Y-up left-handed"},
                {{0, 0, 1}, {1, 0, 0}, false, "Z-up right-handed"},
                {{0, 0, 1}, {0, 1, 0}, true, "Z-up left-handed"},
                {{0, -1, 0}, {0, 0, 1}, false, "Y-down"}};
  for (const auto& w : worlds) {
    m::WorldUp up;
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> h(-0.3, 0.3), p(-0.8, 0.8);
    for (int i = 0; i < 64; ++i) up.Observe(Camera(w.up, w.north, h(rng), p(rng), w.lh));
    char what[96];
    std::snprintf(what, sizeof(what), "world up learned (%s)", w.name);
    Expect(up.Known() && m::AngleBetween(up.Up(), w.up) < 1e-6, what);
  }
  // A camera that never turns sideways says nothing of up.
  m::WorldUp still;
  for (int i = 0; i < 64; ++i) still.Observe(Camera({0, 1, 0}, {0, 0, 1}, 0.2, 0.01 * i, true));
  Expect(!still.Known(), "no up from a camera that only looks up and down");
}

void TurnsAddUp() {
  for (bool lh : {true, false}) {
    const m::Vec3 up{0, 0, 1};
    const m::Axes a = Camera(up, {1, 0, 0}, 0.7, -0.3, lh);
    const m::Axes b = m::Turned(a, up, Deg(3), Deg(-2));
    const m::Orientation oa = m::OrientationOf(a, up), ob = m::OrientationOf(b, up);
    Expect(Near(m::Wrapped(ob.heading - oa.heading), Deg(3), 1e-9), "a heading turn adds to the heading");
    Expect(Near(ob.pitch - oa.pitch, Deg(-2), 1e-9), "a pitch turn adds to the pitch");
    Expect(m::Sound(b), "a turned camera is still a camera");
    // The game's own turn, read back the same way.
    const m::Axes c = Camera(up, {1, 0, 0}, 0.75, -0.25, lh);
    const m::Orientation oc = m::OrientationOf(c, up);
    const m::Axes d = m::Turned(a, up, m::Wrapped(oc.heading - oa.heading), oc.pitch - oa.pitch);
    Expect(m::AngleBetween(d.fwd, c.fwd) < 1e-9 && m::AngleBetween(d.right, c.right) < 1e-9,
           "turning by the read difference reaches the game's camera");
  }
}

void MouseIsMeasured() {
  m::MouseAxis axis;
  std::mt19937 rng(3);
  std::normal_distribution<double> sway(0, Deg(0.05));
  std::uniform_int_distribution<int> counts(-60, 60);
  const double per = -Deg(0.022);
  for (int i = 0; i < 200; ++i) {
    const int c = counts(rng);
    axis.Observe(c, per * c + (c != 0 ? sway(rng) * 0.1 : 0));
  }
  Expect(axis.Known() && Near(axis.PerCount(), per, std::fabs(per) * 0.05), "a count's turn is measured");
  Expect(axis.Trusted(), "a measure that foretells is trusted");
  // The mouse moves a menu's pointer: the camera stands still.
  for (int i = 0; i < 40; ++i) axis.Observe(30, 0);
  Expect(!axis.Trusted(), "no trust while the camera does not follow the mouse");
}

// A game's projection: left-handed (w from +z) or right-handed (w from -z), reversed depth.
m::Mat4 Projection(bool lh, double fov_y = Deg(70), double aspect = 16.0 / 9.0) {
  const double ys = 1 / std::tan(fov_y / 2), xs = ys / aspect, n = 0.1;
  const float s = lh ? 1.f : -1.f;
  // Reversed, infinite far: depth n/z.
  return {float(xs), 0, 0, 0, 0, float(ys), 0, 0, 0, 0, 0, s, 0, 0, float(n), 0};
}
// The game's view matrix, as it builds it (forward along +z or -z), at `pos`.
m::Mat4 GameView(const m::Axes& a, bool lh, const double* pos) { return m::WorldToView(a, lh ? 1 : -1, pos); }

void CamerasMatchTheGame() {
  for (bool lh : {true, false}) {
    const m::Vec3 up{0, 1, 0};
    const m::Axes before = Camera(up, {0, 0, 1}, 0.1, 0.05, lh), now = Camera(up, {0, 0, 1}, 0.13, 0.04, lh);
    const m::Mat4 proj = Projection(lh);
    const double p0[3] = {1, 2, 3}, p1[3] = {1.02, 2, 3.01};
    // The game's clipToPrevClip: clip now -> world -> clip before.
    const m::Mat4 vp_now = m::Multiply(GameView(now, lh, p1).data(), proj.data());
    const m::Mat4 vp_before = m::Multiply(GameView(before, lh, p0).data(), proj.data());
    m::Mat4 inv{};
    Expect(m::Invert(vp_now.data(), inv), "invertible");
    const m::Mat4 game = m::Multiply(inv.data(), vp_before.data());
    Expect(m::ForwardSign(proj.data()) == (lh ? 1 : -1), "the forward sign is read from the projection");
    const double right_sign = m::PrevClipMismatch(now, proj.data(), before, proj.data(), game.data(), lh ? 1 : -1);
    const double wrong_sign = m::PrevClipMismatch(now, proj.data(), before, proj.data(), game.data(), lh ? -1 : 1);
    char what[96];
    std::snprintf(what, sizeof(what), "built cameras agree with the game's (%s)", lh ? "left-handed" : "right-handed");
    Expect(right_sign >= 0 && right_sign < 1.0, what);
    Expect(wrong_sign > 50 || wrong_sign < 0, "the wrong forward sign does not agree");
    m::PrevClipCheck check;
    for (int i = 0; i < 40; ++i)
      check.Observe(now, proj.data(), before, proj.data(), game.data(), m::AngleBetween(now.fwd, before.fwd));
    Expect(check.Agrees(), "the check lets the warp run");
  }
}

void MatrixBufferInverts() {
  const m::Mat4 proj = Projection(true);
  const m::Axes a = Camera({0, 1, 0}, {0, 0, 1}, 0, 0, true), b = m::Turned(a, {0, 1, 0}, Deg(2), Deg(1));
  const m::Mat4 va = m::WorldToView(a, 1), vb = m::WorldToView(b, 1);
  float buffer[32];
  Expect(m::MatrixBuffer(vb.data(), proj.data(), va.data(), proj.data(), buffer), "matrix buffer built");
  const m::Mat4 product = m::Multiply(buffer, buffer + 16);
  double off = 0;
  for (int i = 0; i < 16; ++i) off = std::max(off, std::fabs(product[i] - (i % 5 == 0 ? 1.0 : 0.0)));
  Expect(off < 1e-4, "the buffer's second half inverts its first");
  // A turn to the right moves the picture's centre to the left: the target's centre comes from right of the
  // drawn picture's centre by (x scale) * tan(2 degrees) in clip units.
  const double centre[4] = {0, 0, 0.5, 1};
  double drawn[4];
  m::Transform(centre, buffer, drawn);
  Expect(Near(drawn[0] / drawn[3], proj[0] * std::tan(Deg(2)), 1e-3), "the warp's turn has the expected size");
}

void PartwayIsBetween() {
  const m::Axes a = Camera({0, 1, 0}, {0, 0, 1}, 0, 0, true), b = Camera({0, 1, 0}, {0, 0, 1}, Deg(4), Deg(2), true);
  const m::Axes mid = m::Partway(a, b, 0.25);
  Expect(m::Sound(mid), "partway is a camera");
  const m::Orientation o = m::OrientationOf(mid, {0, 1, 0}), oa = m::OrientationOf(a, {0, 1, 0});
  Expect(Near(m::Wrapped(o.heading - oa.heading), Deg(1), Deg(0.02)) && Near(o.pitch - oa.pitch, Deg(0.5), Deg(0.02)),
         "a quarter of the way is a quarter of the turn");
}
// 1.13.0: a camera circling the player (third person) moves as it turns; the game's positions are used once the
// game's clipToPrevClip agrees with them at near points.
void PositionsAreChecked() {
  for (bool lh : {true, false}) {
    const m::Vec3 up{0, 1, 0}, pivot{0, 1, 5};
    const m::Axes before = Camera(up, {0, 0, 1}, 0.1, 0.05, lh), now = Camera(up, {0, 0, 1}, 0.13, 0.04, lh);
    const m::Mat4 proj = Projection(lh);
    const int sign = lh ? 1 : -1;
    Expect(Near(m::NearPlane(proj.data(), sign), 0.1, 1e-6), "the near plane is read from the projection");
    const m::Vec3 pb = m::Sub(pivot, m::Mul(before.fwd, 3)), pn = m::Sub(pivot, m::Mul(now.fwd, 3));
    const double at_b[3] = {pb.x, pb.y, pb.z}, at_n[3] = {pn.x, pn.y, pn.z};
    const m::Mat4 vp_now = m::Multiply(GameView(now, lh, at_n).data(), proj.data());
    const m::Mat4 vp_before = m::Multiply(GameView(before, lh, at_b).data(), proj.data());
    m::Mat4 inv{};
    Expect(m::Invert(vp_now.data(), inv), "invertible");
    const m::Mat4 game = m::Multiply(inv.data(), vp_before.data());
    const double d = 50 * m::NearPlane(proj.data(), sign);
    const m::Vec3 moved = m::Sub(pb, pn), wrong = m::Mul(moved, -2);
    const double with = m::PrevClipMismatch(now, proj.data(), before, proj.data(), game.data(), sign, &moved, d);
    const double without = m::PrevClipMismatch(now, proj.data(), before, proj.data(), game.data(), sign, nullptr, d);
    const double off = m::PrevClipMismatch(now, proj.data(), before, proj.data(), game.data(), sign, &wrong, d);
    Expect(with >= 0 && with < 0.5, "with the positions the near points agree");
    Expect(without > 2, "without them a circling camera's near points do not");
    m::PositionCheck right, bad;
    for (int i = 0; i < 40; ++i) {
      right.Observe(with, without);
      bad.Observe(off, without);
    }
    Expect(right.Agrees(), "positions that agree are used");
    Expect(!bad.Agrees(), "positions that do not are not");
  }
}
}  // namespace

int main() {
  WorldUpIsLearned();
  TurnsAddUp();
  MouseIsMeasured();
  CamerasMatchTheGame();
  MatrixBufferInverts();
  PartwayIsBetween();
  PositionsAreChecked();
  if (g_failed == 0) std::printf("frame_warp_tests: all passed\n");
  return g_failed == 0 ? 0 : 1;
}
