#pragma once
// gameprofile.1 (V1.8.1): the motion-vector reading an engine is known to use, for the audit to expect
// (live_policy::Audit::Hint) in a game that has none of its own from an earlier run. No API and no state.
//
// An encoding belongs to the engine, not to the game: every game of one engine in the logs up to 22 Dec 2026 proved the
// same reading, and each still learned it from nothing. A hint never stands in for the proof. The reading named here has
// to be the cheapest of all against the game's own pictures, and one that does not fit is not taken.
//
// Readings are named against the presented frame, the right way up. What each line rests on:
//   Unreal Engine 4        Jedi Fallen Order, Days Gone, Darksiders III, Grounded: proven in all four
//   Unreal Engine 5        the engine's published encoding (Bias::eUnreal5); no game has run it yet
//   FromSoftware           Elden Ring (DirectX 12), Sekiro (DirectX 11)
//   Unity, built-in        Subnautica, The Forest (DirectX 11); its scene textures are stored upside down
//   Frostbite              Mirror's Edge Catalyst
//   Creation Engine        Fallout 4 (1.11.240, DirectX 11)
// Unity's scriptable pipelines are left out: no log has a reading proven in one from the game's own texture.
#include "scene_feed/live_policy.h"
#include <cstdint>
#include <string_view>

namespace scene_feed::engine_motion
{
// eUnreal: Unreal Engine of a version that was not found.
enum class Family : uint32_t { eNone = 0, eUnreal, eUnreal4, eUnreal5, eFromSoftware, eUnityBuiltIn, eFrostbite, eCreation };

inline const char* FamilyName(Family family) noexcept
{
    switch (family) {
    case Family::eUnreal: return "Unreal Engine";
    case Family::eUnreal4: return "Unreal Engine 4";
    case Family::eUnreal5: return "Unreal Engine 5";
    case Family::eFromSoftware: return "FromSoftware's engine";
    case Family::eUnityBuiltIn: return "Unity's built-in pipeline";
    case Family::eFrostbite: return "Frostbite";
    case Family::eCreation: return "Creation Engine";
    default: return "no engine";
    }
}

// From what the card found (engine_fingerprint::Verdict): the engine's key, flavour and pipeline.
inline Family FamilyOf(std::string_view engine, std::string_view flavour, std::string_view pipeline) noexcept
{
    if (engine == "unreal") return flavour == "ue4" ? Family::eUnreal4 : flavour == "ue5" ? Family::eUnreal5
        : flavour.empty() ? Family::eUnreal : Family::eNone;
    if (engine == "fromsoftware") return Family::eFromSoftware;
    if (engine == "unity") return pipeline == "built-in" ? Family::eUnityBuiltIn : Family::eNone;
    if (engine == "frostbite") return Family::eFrostbite;
    if (engine == "creation") return Family::eCreation;
    return Family::eNone;
}

// The reading expected of a velocity target of this view format. False: none is known.
inline bool UsualReading(Family family, DXGI_FORMAT format, live_policy::Hypothesis& out) noexcept
{
    using live_policy::Bias;
    using live_policy::Hypothesis;
    using live_policy::Units;
    const bool two = format == DXGI_FORMAT_R16G16_UNORM, four = format == DXGI_FORMAT_R16G16B16A16_UNORM;
    const bool floats = format == DXGI_FORMAT_R16G16_FLOAT;
    switch (family) {
    case Family::eUnreal4:
        if (two || four) { out = Hypothesis{Bias::eUnreal, Units::eNdc, -1, 1}; return true; }
        return false;
    case Family::eUnreal5:
        if (two || four) { out = Hypothesis{Bias::eUnreal5, Units::eNdc, -1, 1}; return true; }
        return false;
    case Family::eUnreal:
        // Both engines have games with four channels; two are what every Unreal Engine 4 game before 4.26 has.
        if (two) { out = Hypothesis{Bias::eUnreal, Units::eNdc, -1, 1}; return true; }
        return false;
    case Family::eFromSoftware:
        if (floats) { out = Hypothesis{Bias::eNone, Units::eNdc, -1, -1}; return true; }
        return false;
    case Family::eUnityBuiltIn:
        if (floats) { out = Hypothesis{Bias::eNone, Units::eUv, -1, 1, true}; return true; }
        return false;
    case Family::eFrostbite:
        if (floats) { out = Hypothesis{Bias::eNone, Units::eNdc, -1, 1}; return true; }
        return false;
    case Family::eCreation:
        if (floats) { out = Hypothesis{Bias::eNone, Units::eUv, 1, 1}; return true; }
        return false;
    default: return false;
    }
}

// A target of a velocity's format that this engine is known to keep something else in. Creation Engine's two unsigned
// channels hold the surface normals: as many draws as the vectors have, so they were tried first, and while they were,
// no pass that reads the vectors was seen as one (Fallout 4, 22 Dec 2026).
inline bool NeverVelocity(Family family, DXGI_FORMAT format) noexcept
{
    return family == Family::eCreation && format == DXGI_FORMAT_R16G16_UNORM;
}

// Where the reading is in a set BuildHypotheses made, or `count`.
inline uint32_t IndexOf(const live_policy::Hypothesis* set, uint32_t count, const live_policy::Hypothesis& reading) noexcept
{
    for (uint32_t index = 0; set && index < count; ++index)
        if (!set[index].declared && set[index].bias == reading.bias && set[index].units == reading.units
            && set[index].signX == reading.signX && set[index].signY == reading.signY && set[index].flipped == reading.flipped)
            return index;
    return count;
}
}
