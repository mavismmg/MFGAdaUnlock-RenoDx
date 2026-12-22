#pragma once
// SceneFeed live: the camera a frame generator is told about, shared by the DLSS-G seat (seat_dlssg.cpp) and the
// OptiScaler FG input (live_opti.cpp), so both send the same matrices (V1.8 alpha.18, camconst.1).
//
// Every matrix here is row major for row vectors (p' = p * M), the layout a generator's constants take them in.
#include "xess/standalone_policy.h"
#include <cmath>
#include <utility>

namespace scene_feed::camera_matrix
{
// The synthetic camera: left handed, these planes and, unless a field of view is known (camfov.1), this vertical one
// (xemfg_standalone::Projection's defaults), all motion in the vectors.
constexpr float kNear = 0.1f;
constexpr float kFar = 10000.0f;
constexpr float kVerticalFov = 1.0471976f;

// Inverts a 4 x 4 matrix (Gauss-Jordan, partial pivoting, in double). False when it has no inverse worth the name.
inline bool Invert(const double in[4][4], double out[4][4]) noexcept
{
    double a[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) a[r][c] = in[r][c];
        a[r][4 + r] = 1.0;
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[pivot][c])) pivot = r;
        if (!(std::fabs(a[pivot][c]) > 1e-9)) return false;
        if (pivot != c)
            for (int k = 0; k < 8; ++k) std::swap(a[c][k], a[pivot][k]);
        const double scale = 1.0 / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= scale;
        for (int r = 0; r < 4; ++r) {
            if (r == c || a[r][c] == 0.0) continue;
            const double factor = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= factor * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            out[r][c] = a[r][4 + c];
            if (!std::isfinite(out[r][c])) return false;
        }
    return true;
}

// ClipToPrevClip and PrevClipToClip from the composer's fit (live::FeedFrame::camera), so the transpose of the
// column-vector matrix the fit is. The fit gives x', y' and w'; the depth row carries this frame's depth over (z' = d),
// which the vectors cannot tell. Mirrored in y when the generator reads the copies turned the presented image's way
// up (S M S, S = diag(1, -1, 1, 1)). False: the fit has no inverse; the frame is told the camera stood still.
inline bool FittedCamera(const float camera[11], bool screen, float toPrevious[16], float fromPrevious[16]) noexcept
{
    const float* c = camera;
    double m[4][4] = {
        {c[0], c[1], c[2], c[3]},
        {c[4], c[5], c[6], c[7]},
        {0.0, 0.0, 1.0, 0.0},
        {c[8], c[9], c[10], 1.0},
    };
    if (screen)
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k)
                if ((r == 1) != (k == 1)) m[r][k] = -m[r][k];
    double inverse[4][4]{};
    if (!Invert(m, inverse)) return false;
    for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 4; ++k) {
            toPrevious[r * 4 + k] = float(m[k][r]);
            fromPrevious[r * 4 + k] = float(inverse[k][r]);
        }
    return true;
}

// The synthetic camera's projection over `aspect` with vertical field of view `verticalFov` (radians; out of range is
// kVerticalFov) and its inverse. Rows (x 0 0 0) (0 y 0 0) (0 0 d 1) (0 0 o 0); the inverse is (1/x 0 0 0) (0 1/y 0 0)
// (0 0 0 1/o) (0 0 1 -d/o). False when the projection has no inverse.
inline bool Projection(float aspect, float verticalFov, bool inverted, float viewToClip[16], float clipToView[16]) noexcept
{
    xemfg_standalone::Projection(aspect, kNear, kFar, verticalFov, inverted, viewToClip);
    const float x = viewToClip[0], y = viewToClip[5], depth = viewToClip[10], offset = viewToClip[14];
    if (x == 0.0f || y == 0.0f || offset == 0.0f) return false;
    const float inverse[16] = {
        1.0f / x, 0, 0, 0,
        0, 1.0f / y, 0, 0,
        0, 0, 0, 1.0f / offset,
        0, 0, 1, -depth / offset,
    };
    for (int i = 0; i < 16; ++i) clipToView[i] = inverse[i];
    return true;
}
}
