#pragma once
// Game inputs (V1.8): what game_inputs.cpp (the hooks, discovery and upscaler calls) and game_inputs_fg.cpp (frame
// generation taken over) share. Not for anyone else.
#include "game_inputs/game_inputs.h"
#include "game_inputs/game_inputs_abi.h"
#include <Windows.h>

namespace game_inputs::internal
{
void Log(const wchar_t* format, ...) noexcept;
// One more call read for `runtime` (the status).
void Count(Runtime runtime) noexcept;
void CountRefused() noexcept;

// Places a MinHook detour on `module`'s export `name`. False: not exported by that module, already hooked by the tap,
// or MinHook refused. `original` receives the trampoline before the hook is enabled.
bool HookExport(HMODULE module, const char* name, void* detour, void** original) noexcept;

// True while this thread runs one of the tap's hooks: an API call nested inside it (a loader module calling into the
// provider module the tap also hooked) passes straight through.
bool Inside() noexcept;
struct Nest
{
    Nest() noexcept;
    ~Nest() noexcept;
    Nest(const Nest&) = delete;
    Nest& operator=(const Nest&) = delete;
};
// The game's frame-generation runtime is making a swap chain on this thread right now, passed on (InsideFrameGeneration).
struct FrameGenerationCreate
{
    FrameGenerationCreate() noexcept;
    ~FrameGenerationCreate() noexcept;
    FrameGenerationCreate(const FrameGenerationCreate&) = delete;
    FrameGenerationCreate& operator=(const FrameGenerationCreate&) = delete;
};
// The tap is making a swap chain for a taken-over context on this thread: never the game's runtime's.
struct TakingOver
{
    TakingOver() noexcept;
    ~TakingOver() noexcept;
    TakingOver(const TakingOver&) = delete;
    TakingOver& operator=(const TakingOver&) = delete;
};
bool TakingOverNow() noexcept;
// A pointer the game passed is a live D3D12 object of that interface (read under an exception guard).
bool IsD3D12Resource(void* pointer) noexcept;
bool IsD3D12List(void* pointer) noexcept;

// ---- game_inputs_fg.cpp
// The FidelityFX API on a context the tap made (TakenFfx): what ffxCreateContext/Configure/Query/Dispatch/Destroy answer.
bool TakenFfx(void* context) noexcept;
// ffxCreateContext with a frame-generation swap chain description, or (after one was taken) a frame generation
// context: true when the tap made it (`result` is the answer), false when the call goes to AMD's runtime.
bool CreateFfx(void** context, abi::ffx::Header* desc, uint32_t& result) noexcept;
uint32_t DestroyFfx(void** context) noexcept;
uint32_t ConfigureFfx(void* context, const abi::ffx::Header* desc) noexcept;
uint32_t QueryFfx(void* context, abi::ffx::Header* desc) noexcept;
uint32_t DispatchFfx(void* context, const abi::ffx::Header* desc) noexcept;
// XeSS frame generation: hooks on a module that exports it (Discover, when a takeover query is set).
void HookXefg(HMODULE module) noexcept;
// The takeover query's answer for a context on `device` (the reason kept for the status).
bool TakeoverWanted(ID3D12Device* device) noexcept;
// For the status: contexts taken over so far, and the last reason one was not.
void FgStatus(uint32_t& takenOver, const char*& why) noexcept;

// The first header of `type` in a FidelityFX description chain, bounded and fault-safe.
const abi::ffx::Header* FindFfx(const abi::ffx::Header* desc, uint64_t type) noexcept;
}
