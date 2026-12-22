#pragma once
// SceneFeed live: Unreal Engine's console variables, set by the mod while the game runs (V1.8 alpha.30).
//
// A DLSS mode needs an Unreal game to render its scene at the mode's size and to upsample in its anti-aliasing pass,
// where DLSS takes the pass's place (live_d3d11.h TaaPass). Unreal's own controls for that are console variables:
//   r.ScreenPercentage                 the scene's size, in percent of the output's
//   r.TemporalAA.Upsampling            the anti-aliasing pass upsamples into the full-size image (1)
//   r.PostProcessing.PreferCompute     the post-processing passes, the anti-aliasing pass among them, in compute (1):
//                                      the pass the observer hands DLSS
// An ini file is read once, at startup, and a game may set these from its own code over it (STAR WARS Jedi: Fallen
// Order stayed at 100 % with r.ScreenPercentage in its Engine.ini). So the mod finds the variables in the game's
// memory and sets them itself, the same way in every Unreal Engine game, with nothing written to a file:
//   - FConsoleManager keeps every console object in a TMap<FString, IConsoleObject*>. A variable's name is an
//     FString's buffer on the heap, and the map's entry holds a pointer to that buffer, the name's length, the
//     buffer's capacity and the object (live_policy::ConsoleEntryOf);
//   - the object is an FConsoleVariable<T>: a vtable in a loaded module, its help text as an FString, and further on
//     its value twice (TConsoleVariableData: the game thread's copy and the render thread's), which the engine reads
//     each frame. indiefix.2: the game's own static record of the variable (TAutoConsoleVariable: vtable, object,
//     pointer to the pair) says where it is, in Unreal Engine 4 and 5 alike (live_policy::ConsoleRecordOffset).
//     Without such records the float variable's value shows it (live_policy::ValuePairOffset); the int variables, of the
//     same layout, keep theirs at the same place. Unreal Engine 5's r.ScreenPercentage is 0 by default, which shows
//     nothing: MISERY and Abiotic Factor had another field of theirs taken for it, and set.
// Compare both copies together before writing. A changed, ambiguous or unaligned field is left alone.
// While enabled a new game value is remembered before reapplying the mode, at most once a second.
// On disable or detach, restore only the values that the mod still owns.
// The search reads memory only where VirtualQuery says it is committed private read-write memory (nothing
// write-combined or uncached), under structured exception handling, on a thread of the mod's own, once per process.
#include <cstddef>
#include <cstdint>

namespace scene_feed::unreal_cvars
{
// Starts the search, once per process (the feed found an Unreal game). It runs on a thread of its own.
void Find() noexcept;

// The feed's setting, checked each second and immediately when it changes between on and off: `on`, the anti-aliasing pass upsampling in compute
// with the scene at `screenPercentage`; off, the game's own values back. kGamesOwn (unrealup.1): the pass upsampling, and
// the screen percentage never touched, so that the game's own resolution setting goes on working.
inline constexpr float kGamesOwn = 0.0f;
void Want(bool on, float screenPercentage) noexcept;

// V1.8.1, for the log: which numbers in r.ScreenPercentage's object, and in what it points to, changed since the last
// call. Reads only. Called with the feed's status lines.
void Watch() noexcept;

struct Status
{
    bool searching = false;
    bool found = false;               // required variables identified, last update accepted
    const char* why = "";             // why not, once the search ended
    float screenPercentage = 0.0f;    // the game thread's copy, as last read (0 or less: the project's default)
    bool exact = false;               // found through the game's own record of the variable
    bool on = false;                  // ours are set
    uint32_t setBacks = 0;            // times the game had set one of ours back
};
Status Snapshot() noexcept;
// One line for the feed's log.
void Describe(char* text, size_t count) noexcept;
}
