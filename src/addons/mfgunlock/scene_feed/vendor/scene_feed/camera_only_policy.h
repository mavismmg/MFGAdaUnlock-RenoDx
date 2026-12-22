#pragma once
// SceneFeed Step 0, the camera-only motion switch: the pure math and decisions (no D3D), unit tested on the CPU.
// camera_only_motion.cpp runs the same math in a compute shader and feeds the sign calibration from a readback grid.
//
// Encoding the game's own way, so its mvecScale stays valid. Per axis:
//     value = sign * (prev_uv - cur_uv) / mvecScale
// where prev comes from sl::Constants::clipToPrevClip (row-major, row-vector convention as sl_matrix_helpers.h
// composes it: prev_clip = [ndc.x ndc.y depth 1] * clipToPrevClip) and uv has y down.
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace scene_feed::camera_only
{
// The calibration grid read back from the GPU, in rows of (game vector, our vector with sign +1).
inline constexpr uint32_t kGridColumns = 64;
inline constexpr uint32_t kGridRows = 36;
inline constexpr uint32_t kGridSamples = kGridColumns * kGridRows;

// A grid sample counts only when both vectors are real motion (about one pixel at 1080p)...
inline constexpr float kMinVectorUv = 0.0005f;
// ...and an axis only votes when both of its components are above noise.
inline constexpr float kMinAxisUv = 0.0002f;
// A moving object's vector disagrees with camera motion in magnitude: outside this ratio the sample is ignored.
inline constexpr float kMaxMagnitudeRatio = 2.0f;
// A frame counts as real camera motion with at least this many usable samples, and a decision needs at least this
// many such frames (the bar in hud_finder_policy.h) and enough votes on each axis.
inline constexpr uint32_t kMinFrameSamples = 128;
inline constexpr uint32_t kMinFrames = 16;
inline constexpr uint64_t kMinAxisSamples = 256;
// (agreeing - disagreeing) / total weight: 0.5 is a three-to-one weighted majority of one sign.
inline constexpr double kMinAgreement = 0.5;
// Windows of unclear votes before the calibration gives up and the game's tag stays forwarded for the session.
inline constexpr uint32_t kMaxWindows = 8;

// A tag's extent inside its resource; an empty extent is the whole resource, one past the edges is clamped to it.
struct Area
{
    uint32_t left = 0, top = 0, width = 0, height = 0;
};

inline Area ResolveExtent(uint32_t left, uint32_t top, uint32_t width, uint32_t height, uint32_t resourceWidth,
    uint32_t resourceHeight) noexcept
{
    Area area;
    if (!width || !height)
    {
        area.width = resourceWidth;
        area.height = resourceHeight;
        return area;
    }
    area.left = left < resourceWidth ? left : resourceWidth;
    area.top = top < resourceHeight ? top : resourceHeight;
    area.width = width < resourceWidth - area.left ? width : resourceWidth - area.left;
    area.height = height < resourceHeight - area.top ? height : resourceHeight - area.top;
    return area;
}

// The camera-only uv delta (previous minus current) of a pixel at (uvX, uvY) with raw depth `depth`: false, with a
// zero delta, when the point has no previous position (w not positive: behind the previous camera).
inline bool CameraDeltaUv(const float (&clipToPrevClip)[16], float uvX, float uvY, float depth, float& deltaX,
    float& deltaY) noexcept
{
    deltaX = deltaY = 0.0f;
    const float ndcX = uvX * 2.0f - 1.0f;
    const float ndcY = 1.0f - uvY * 2.0f;
    const float position[4]{ndcX, ndcY, depth, 1.0f};
    float previous[4]{};
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
            previous[column] += position[row] * clipToPrevClip[row * 4 + column];
    if (!(previous[3] > 1e-9f))
        return false;
    const float prevNdcX = previous[0] / previous[3];
    const float prevNdcY = previous[1] / previous[3];
    deltaX = (prevNdcX * 0.5f + 0.5f) - uvX;
    deltaY = (0.5f - prevNdcY * 0.5f) - uvY;
    return true;
}

// The value the shader writes for a uv delta, in the game's own encoding.
inline float EncodeMotion(float deltaUv, int sign, float mvecScale) noexcept
{
    return static_cast<float>(sign) * deltaUv / mvecScale;
}

// What a frame's sl::Constants has to say for the camera-only path (copied out by the slSetConstants hook).
struct FrameConstants
{
    float clipToPrevClip[16]{};
    float mvecScaleX = 0.0f, mvecScaleY = 0.0f;
    bool reset = false;
    bool cameraMotionIncluded = false;
    bool motionVectors3D = false;
};

inline bool UsableScale(float scale) noexcept
{
    return std::isfinite(scale) && std::fabs(scale) > 1e-7f && std::fabs(scale) < 1e7f;
}

// Null when the constants can drive the camera-only path; otherwise the reason (a short name for the log).
inline const char* ConstantsRejection(const FrameConstants& constants) noexcept
{
    if (constants.reset)
        return "reset";
    if (!constants.cameraMotionIncluded)
        return "camera_motion_not_included";
    if (constants.motionVectors3D)
        return "motion_vectors_3d";
    if (!UsableScale(constants.mvecScaleX) || !UsableScale(constants.mvecScaleY))
        return "mvec_scale";
    bool anyValue = false;
    for (float value : constants.clipToPrevClip)
    {
        if (!std::isfinite(value))
            return "clip_to_prev_clip";
        if (value != 0.0f)
            anyValue = true;
    }
    if (!anyValue)
        return "clip_to_prev_clip";
    return nullptr;
}

// One point of the calibration grid: both vectors in uv per frame (the game's value * mvecScale), ours with sign +1.
struct CalibrationSample
{
    float gameX, gameY, oursX, oursY;
};

enum class FitState : uint32_t
{
    eCollecting,
    eLocked,
    eFailed
};

inline const char* FitStateName(FitState state) noexcept
{
    switch (state)
    {
    case FitState::eCollecting: return "collecting";
    case FitState::eLocked: return "locked";
    case FitState::eFailed: return "failed";
    }
    return "unknown";
}

// One axis of the fit. sign is 0 until the calibration is locked.
struct AxisFit
{
    int sign = 0;
    float slope = 0.0f;     // least squares game/ours through the origin: +1 or -1 with matching scale
    float agreement = 0.0f; // signed: (agreeing - disagreeing) / total weight
    uint64_t samples = 0;
};

// Decides the sign per axis from the grids of frames with real camera motion. Moving objects fall out on magnitude.
class SignCalibrator
{
public:
    // True when the frame counted as real camera motion.
    bool AddFrame(const CalibrationSample* samples, size_t count) noexcept
    {
        if (state_ != FitState::eCollecting || !samples)
            return false;
        Tally x, y;
        uint32_t usable = 0;
        for (size_t index = 0; index < count; ++index)
        {
            const CalibrationSample& sample = samples[index];
            if (!std::isfinite(sample.gameX) || !std::isfinite(sample.gameY) || !std::isfinite(sample.oursX)
                || !std::isfinite(sample.oursY))
                continue;
            const float gameLength = std::sqrt(sample.gameX * sample.gameX + sample.gameY * sample.gameY);
            const float oursLength = std::sqrt(sample.oursX * sample.oursX + sample.oursY * sample.oursY);
            if (gameLength < kMinVectorUv || oursLength < kMinVectorUv)
                continue;
            if (gameLength > oursLength * kMaxMagnitudeRatio || oursLength > gameLength * kMaxMagnitudeRatio)
                continue;
            ++usable;
            AddAxis(x, sample.gameX, sample.oursX);
            AddAxis(y, sample.gameY, sample.oursY);
        }
        if (usable < kMinFrameSamples)
        {
            if (!frames_)
                reason_ = "no_camera_motion";
            return false;
        }
        ++frames_;
        usable_ += usable;
        Merge(x_, x);
        Merge(y_, y);
        Evaluate();
        return true;
    }

    FitState State() const noexcept { return state_; }
    const AxisFit& X() const noexcept { return fitX_; }
    const AxisFit& Y() const noexcept { return fitY_; }
    uint32_t Frames() const noexcept { return frames_; }
    uint32_t Windows() const noexcept { return windows_; }
    uint64_t Samples() const noexcept { return usable_; }
    const char* Reason() const noexcept { return reason_; }

private:
    struct Tally
    {
        double agree = 0.0, disagree = 0.0, gameOurs = 0.0, oursOurs = 0.0;
        uint64_t samples = 0;
    };

    static void AddAxis(Tally& tally, float game, float ours) noexcept
    {
        const float gameMagnitude = std::fabs(game);
        const float oursMagnitude = std::fabs(ours);
        if (gameMagnitude < kMinAxisUv || oursMagnitude < kMinAxisUv)
            return;
        const double weight = gameMagnitude < oursMagnitude ? gameMagnitude : oursMagnitude;
        if ((game > 0.0f) == (ours > 0.0f))
            tally.agree += weight;
        else
            tally.disagree += weight;
        tally.gameOurs += static_cast<double>(game) * static_cast<double>(ours);
        tally.oursOurs += static_cast<double>(ours) * static_cast<double>(ours);
        ++tally.samples;
    }

    static void Merge(Tally& into, const Tally& from) noexcept
    {
        into.agree += from.agree;
        into.disagree += from.disagree;
        into.gameOurs += from.gameOurs;
        into.oursOurs += from.oursOurs;
        into.samples += from.samples;
    }

    static AxisFit Fit(const Tally& tally) noexcept
    {
        AxisFit fit;
        fit.samples = tally.samples;
        const double total = tally.agree + tally.disagree;
        if (total > 0.0)
        {
            const double agreement = (tally.agree - tally.disagree) / total;
            fit.agreement = static_cast<float>(agreement);
            fit.sign = agreement > 0.0 ? 1 : -1;
        }
        if (tally.oursOurs > 0.0)
            fit.slope = static_cast<float>(tally.gameOurs / tally.oursOurs);
        return fit;
    }

    void Evaluate() noexcept
    {
        if (frames_ < kMinFrames)
        {
            reason_ = "collecting_frames";
            return;
        }
        if (x_.samples < kMinAxisSamples)
        {
            reason_ = "collecting_x_motion";
            return;
        }
        if (y_.samples < kMinAxisSamples)
        {
            reason_ = "collecting_y_motion";
            return;
        }
        fitX_ = Fit(x_);
        fitY_ = Fit(y_);
        if (std::fabs(fitX_.agreement) < kMinAgreement || std::fabs(fitY_.agreement) < kMinAgreement)
        {
            fitX_.sign = fitY_.sign = 0;
            ++windows_;
            reason_ = "no_clear_majority";
            x_ = Tally{};
            y_ = Tally{};
            frames_ = 0;
            usable_ = 0;
            if (windows_ >= kMaxWindows)
                state_ = FitState::eFailed;
            return;
        }
        state_ = FitState::eLocked;
        reason_ = "locked";
    }

    FitState state_ = FitState::eCollecting;
    Tally x_{}, y_{};
    AxisFit fitX_{}, fitY_{};
    uint32_t frames_ = 0, windows_ = 0;
    uint64_t usable_ = 0;
    const char* reason_ = "no_camera_motion";
};
}
