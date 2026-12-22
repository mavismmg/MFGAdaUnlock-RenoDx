#pragma once
// discovery.1 (V1.8): what a player's log needs for us to bring SceneFeed to a game or engine we have not seen.
//
// Three things go into the ordinary log, with no capture and nothing for the player to switch on:
//   - the game card (SCENEFEED_CARD lines), once a process: the engine and its version with the evidence for them
//     (engine_fingerprint.h), the store, how the mod got in (its file name, and the proxy names the executable
//     imports), the graphics modules and layers, the middleware with versions, overlays and tools, anti-cheat, and the
//     feed's gate. A game no signature knows gets the evidence a person needs to tell: the executable's folder, the
//     root's, the game's own modules and the largest file kinds. Then a line per swap chain the game makes;
//   - the report (SCENEFEED_REPORT lines): one "fact" line per thing SceneFeed needs from an engine (depth, velocity,
//     camera, jitter, the anti-aliasing pass, the resolution route, presentation, DLSS, the generator), each ok,
//     open, missing or blocked with what was measured and the runner-up, then the blockers found. Every two minutes,
//     when the menu's "Save report" is pressed, and at session end (session_diagnostics' closing record);
//   - the status file's discovery* keys (patcher.cpp, discovery_status.h), and the menu's Engine row.
//
// Paths in it start at the game's root or at %USERPROFILE%; no account or machine name and no image data is written.
// [SceneFeed] Discovery=0 in RTX40MFG-UI.ini turns all of it off.
#include <Windows.h>
#include <dxgi1_2.h>
#include <cstdint>
#include <string>

namespace scene_feed::engine_motion { enum class Family : uint32_t; }

namespace scene_feed::discovery
{
// The feed's gate was decided (live.cpp DecideGate). Starts the card's thread once a process; the card is written
// when the game's first swap chain is seen (its code is unpacked and its window exists by then), or after 20 s.
// `detail`: the module or file behind a refusal, or null.
void OnGate(bool wanted, const char* refusal, const wchar_t* detail) noexcept;

// enginedll.1: called by the patch worker about once a second. The gate is decided when the game makes its first swap
// chain, so a game whose DirectX the mod never sees got no card at all, only a log that stops (GitHub issue 251). After
// 30 s without one the card is written anyway, with the game's DLLs that look DirectX up themselves.
void WatchForGraphics() noexcept;

// A swap chain the game asked for (live.cpp SeatForD3D12 / CreateD3D11), before the feed decides anything about it.
// `api`: "d3d11" or "d3d12".
void OnChain(const char* api, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc) noexcept;

// What the feed measured, from its present (live.cpp, about once a second). The strings are the feed's static names;
// they are copied.
struct Facts
{
    const char* state = "";            // live_policy::FeedStateName
    const char* seat = "";             // live_policy::SeatName
    bool bridged = false;
    uint64_t frames = 0, fed = 0;

    bool depth = false;                // scene depth reaches the generator this frame
    bool depthEmpty = false;             // the target found is one the game never writes to (2D)
    uint32_t depthWidth = 0, depthHeight = 0, depthFormat = 0, depthDraws = 0, depthTargets = 0;
    bool reversedKnown = false, reversed = false;
    bool rowsMirrored = false;
    const char* rowsOnWordOf = "";     // live_policy::FlipSourceName
    const char* edges = "";            // live_policy::OrientName of the edge votes

    uint32_t velocityFormat = 0, velocityWidth = 0, velocityHeight = 0, velocityDraws = 0, velocityCandidates = 0;
    const char* audit = "";            // live_policy::AuditStateName
    uint32_t auditPairs = 0, rejections = 0, losses = 0;
    double bestRatio = 1.0, runnerUpRatio = 1.0, noData = 0.0;
    char best[32]{}, runnerUp[32]{};   // live_policy::DescribeHypothesis
    const char* motion = "";           // live_policy::MotionSourceName of what was written

    bool gameCamera = false;           // the game's own camera this frame (Unreal's view buffer)
    uint64_t gameCameraFrames = 0;     // frames it was read on
    bool unityLens = false;
    float unityFov = 0.0f;
    const char* generatorLens = "";    // seat_dlssg's lens source
    float generatorFov = 0.0f;
    uint64_t pictureFits = 0;          // the DLSS-G seat's fitted cameras (picture or vectors)

    uint32_t gameJitterPeriod = 0;
    bool taaLeftOut = false, taaKept = false;
    bool unreal = false;               // the window is Unreal Engine's
    uint64_t taaOffered = 0, taaTaken = 0;   // a DirectX 12 game's anti-aliasing pass (d3d12taa.1)
    const char* taaRefused = "";
    uint64_t sceneFrames = 0, sceneShown = 0;   // the scene event (Unity, Unreal's pass)
    bool sceneGivenUp = false;

    const char* dlss = "";             // live_policy::DlssStateName
    const char* dlssQuality = "";
    const char* dlssWhy = "";
    uint64_t dlssFrames = 0;
    const char* resolutionWhy = "";
    const char* unityRuntime = "";     // unity_screen::RuntimeName
    bool fromsoftware = false;         // fromsoft_screen found CS::CSWindowImp

    bool dlssgOn = false;
    uint32_t dlssgStatus = 0, dlssgPresented = 0, dlssgMax = 0;

    char observer[400]{};              // the observer's own line (live11/live12/bridge Describe)
};
void UpdateFacts(const Facts& facts) noexcept;

// The menu's "Save report": the report into the log now. False when there is nothing to report yet.
bool RequestReport() noexcept;

// For the menu: the card's engine, once written.
struct Card
{
    bool ready = false;
    bool tested = false;
    char engine[40]{};                 // display name, "Unknown" when no engine is claimed
    char version[24]{};
    char confidence[8]{};
};
Card Snapshot() noexcept;

// gameprofile.1: whose motion-vector encoding this game's is expected to be (engine_motion.h), eNone before the card is
// written, with Discovery=0 and for an engine none is known of. No lock: the feed asks every frame while it learns.
engine_motion::Family MotionFamily() noexcept;

// ",\"discoveryEngine\":...,..." for the status file (flat keys, discovery_status.h), or "" before the card is written.
std::string StatusJson();
}
