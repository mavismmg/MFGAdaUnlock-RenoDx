#pragma once
// SceneFeed (V1.8 ue3res.1): reading Unreal Engine 3's own SETRES command out of the game's code, so a DLSS mode picked
// in the mod's menu sets the resolution a UE3 game renders at, live, as UE3's console command "SETRES WxH" does
// (scene_feed/ue3_screen.h asks it). Nothing here touches the game: these are the decisions over its bytes, checked on
// the CPU by tests/scene_feed/ue3_policy_tests.cpp on excerpts of XCOM 2 and XCOM 2 War of the Chosen.
//
// UE3 handles SETRES in UGameViewportClient::Exec(const TCHAR* Cmd, FOutputDevice& Ar), the one function that loads the
// address of the literal L"SETRES". `this` there is the client's FExec part, a fixed distance into the object
// (the object's own virtual calls go through `this - thisAdjust`); the client's Viewport and ViewportFrame are members
// right after it. Its first steps hand the command to GEngine's own Exec: GEngine, a global pointer in the
// executable's data, is loaded there. The SETRES branch reads the size, keeps the viewport's full-screen state
// (Viewport->IsFullscreen(), a virtual call) and calls ViewportFrame->Resize(X, Y, Fullscreen, -1, -1, -1) (another;
// XCOM 2's has a borderless flag before the two positions, which "SETRES WxH" leaves at -1 as well).
//
// Every piece is read from the instructions themselves (registers, offsets, vtable slots), each exactly where it is
// expected and only once; anything else is no route (the game is left alone, with the reason).
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace scene_feed::ue3_policy
{
// x64 register numbers (rax 0 ... r15 15).
inline constexpr uint8_t kNoRegister = 0xFF;
inline constexpr size_t kPrologueBytes = 0x100;   // where the prologue's pieces are looked for
inline constexpr size_t kBranchBytes = 0x200;     // where the SETRES branch's pieces are looked for, from the literal's load

// The command's literal as the executable stores it (UTF-16, NUL-terminated).
inline constexpr char16_t kSetres[] = u"SETRES";

struct Prologue
{
    bool ok = false;
    uint8_t thisRegister = kNoRegister;   // the register `this` is kept in (mov reg, rcx)
    uint32_t thisAdjust = 0;              // the object starts this far before `this` (lea rcx, [reg - thisAdjust])
    uint32_t engineLoad = 0;              // offset of "mov rcx, [rip + disp32]" (GEngine) from the function's start
    int32_t engineDisp = 0;               // its disp32: GEngine is at start + engineLoad + 7 + engineDisp
    uint8_t engineExec = 0;               // GEngine's FExec part (add rcx, imm8)
    const char* why = "";
};

struct Branch
{
    bool ok = false;
    uint8_t thisRegister = kNoRegister;   // the register the members are read through
    uint32_t viewport = 0, frame = 0;     // Viewport and ViewportFrame, from `this`
    uint32_t isFullscreen = 0;            // FViewport::IsFullscreen's vtable offset
    uint32_t resize = 0;                  // FViewportFrame::Resize's vtable offset
    const char* why = "";
};

// mov r64, rcx (REX.W 8B, mod 11, rm rcx): the register, or kNoRegister.
inline uint8_t MoveFromRcx(const uint8_t* at) noexcept
{
    if ((at[0] != 0x48 && at[0] != 0x4C) || at[1] != 0x8B || (at[2] & 0xC7) != 0xC1) return kNoRegister;
    const uint8_t reg = uint8_t(((at[2] >> 3) & 7) + (at[0] == 0x4C ? 8 : 0));
    return reg == 1 || reg == 4 ? kNoRegister : reg;   // rcx itself, rsp
}

// An instruction on [reg + disp8] (mod 01, rm reg & 7, no SIB: rsp and r12 need one): its REX.W(B) prefix and modrm.
inline bool OnRegister(uint8_t rex, uint8_t modrm, uint8_t reg, uint8_t regField) noexcept
{
    if ((reg & 7) == 4) return false;
    const uint8_t wantRex = uint8_t(0x48 | (reg >= 8 ? 1 : 0));
    const uint8_t wantModrm = uint8_t(0x40 | (regField << 3) | (reg & 7));
    return rex == wantRex && modrm == wantModrm;
}

// The prologue of UGameViewportClient::Exec: `bytes` from its first byte, `size` readable.
inline Prologue DecodePrologue(const uint8_t* bytes, size_t size) noexcept
{
    Prologue out;
    if (!bytes || size < 32) { out.why = "prologue_short"; return out; }
    const size_t end = size < kPrologueBytes ? size : kPrologueBytes;
    // `this` kept: the first mov r64, rcx.
    size_t movedAt = 0;
    for (size_t i = 0; i + 3 <= end && out.thisRegister == kNoRegister; ++i) {
        const uint8_t reg = MoveFromRcx(bytes + i);
        if (reg != kNoRegister) { out.thisRegister = reg; movedAt = i; }
    }
    if (out.thisRegister == kNoRegister) { out.why = "no_this_register"; return out; }
    // The object's own virtual call (ScriptConsoleExec): mov rax, [this - N] (8B, reg field rax), then within a few
    // instructions lea rcx, [this - N] (8D, reg field rcx) with the same N. Other parts' calls (lea rcx, [this - 8];
    // mov rax, [rcx]) have no such pair.
    uint32_t adjusts = 0;
    for (size_t i = movedAt + 3; i + 4 <= end; ++i) {
        if (bytes[i + 1] != 0x8B || !OnRegister(bytes[i], bytes[i + 2], out.thisRegister, 0)) continue;
        const int8_t disp = int8_t(bytes[i + 3]);
        if (disp >= 0) continue;
        bool paired = false;
        for (size_t j = i + 4; j + 4 <= end && j < i + 4 + 0x20 && !paired; ++j)
            paired = bytes[j + 1] == 0x8D && OnRegister(bytes[j], bytes[j + 2], out.thisRegister, 1) && bytes[j + 3] == bytes[i + 3];
        if (!paired) continue;
        if (adjusts++ == 0) out.thisAdjust = uint32_t(-int32_t(disp));
        else if (out.thisAdjust != uint32_t(-int32_t(disp))) { out.why = "this_adjust_ambiguous"; return out; }
    }
    if (!adjusts) { out.why = "no_this_adjust"; return out; }
    // GEngine's Exec: mov rcx, [rip + disp32]; add rcx, imm8; mov rax, [rcx].
    uint32_t loads = 0;
    for (size_t i = 0; i + 14 <= end; ++i) {
        if (bytes[i] != 0x48 || bytes[i + 1] != 0x8B || bytes[i + 2] != 0x0D || bytes[i + 7] != 0x48 || bytes[i + 8] != 0x83
            || bytes[i + 9] != 0xC1 || bytes[i + 11] != 0x48 || bytes[i + 12] != 0x8B || bytes[i + 13] != 0x01)
            continue;
        if (loads++) { out.why = "engine_load_ambiguous"; return out; }
        out.engineLoad = uint32_t(i);
        std::memcpy(&out.engineDisp, bytes + i + 3, sizeof(out.engineDisp));
        out.engineExec = bytes[i + 10];
    }
    if (!loads) { out.why = "no_engine_load"; return out; }
    out.ok = true;
    return out;
}

// The SETRES branch: `bytes` from the instruction that loads the literal's address, `size` readable; `thisRegister`
// as the prologue found it.
inline Branch DecodeSetres(const uint8_t* bytes, size_t size, uint8_t thisRegister) noexcept
{
    Branch out;
    out.thisRegister = thisRegister;
    if (!bytes || size < 64 || thisRegister == kNoRegister) { out.why = "branch_short"; return out; }
    const size_t end = size < kBranchBytes ? size : kBranchBytes;
    // The branch's first test: cmp qword [this + d], 0 twice (Viewport, then ViewportFrame), within its first steps.
    uint32_t members[2]{};
    uint32_t found = 0;
    for (size_t i = 0; i + 5 <= 0x40 && i + 5 <= end && found < 2; ++i) {
        if (bytes[i + 1] != 0x83 || bytes[i + 4] != 0x00 || !OnRegister(bytes[i], bytes[i + 2], thisRegister, 7)) continue;
        members[found++] = bytes[i + 3];
    }
    if (found < 2) { out.why = "no_member_checks"; return out; }
    out.viewport = members[0];
    out.frame = members[1];
    if (!out.viewport || !out.frame || out.viewport == out.frame || out.viewport % 8 || out.frame % 8) {
        out.why = "members_odd";
        return out;
    }
    // Viewport->IsFullscreen(): mov rcx, [this + viewport]; mov rdx, [rcx]; call [rdx + disp32].
    uint32_t fullscreens = 0;
    for (size_t i = 0; i + 13 <= end; ++i) {
        if (bytes[i + 1] != 0x8B || !OnRegister(bytes[i], bytes[i + 2], thisRegister, 1) || uint32_t(bytes[i + 3]) != out.viewport
            || bytes[i + 4] != 0x48 || bytes[i + 5] != 0x8B || bytes[i + 6] != 0x11 || bytes[i + 7] != 0xFF || bytes[i + 8] != 0x92)
            continue;
        int32_t slot = 0;
        std::memcpy(&slot, bytes + i + 9, sizeof(slot));
        if (fullscreens++) { out.why = "fullscreen_ambiguous"; return out; }
        if (slot <= 0 || slot % 8 || slot > 0x800) { out.why = "fullscreen_slot_odd"; return out; }
        out.isFullscreen = uint32_t(slot);
    }
    if (!fullscreens) { out.why = "no_fullscreen_call"; return out; }
    // ViewportFrame->Resize(...): mov rcx, [this + frame]; mov rax, [rcx]; then call [rax + imm8] within a few stores.
    uint32_t resizes = 0;
    for (size_t i = 0; i + 7 <= end; ++i) {
        if (bytes[i + 1] != 0x8B || !OnRegister(bytes[i], bytes[i + 2], thisRegister, 1) || uint32_t(bytes[i + 3]) != out.frame
            || bytes[i + 4] != 0x48 || bytes[i + 5] != 0x8B || bytes[i + 6] != 0x01)
            continue;
        size_t call = 0;
        for (size_t j = i + 7; j + 3 <= end && j < i + 7 + 0x28; ++j)
            if (bytes[j] == 0xFF && bytes[j + 1] == 0x50) { call = j; break; }
        if (!call) continue;
        if (resizes++) { out.why = "resize_ambiguous"; return out; }
        out.resize = bytes[call + 2];
    }
    if (!resizes) { out.why = "no_resize_call"; return out; }
    if (!out.resize || out.resize % 8) { out.why = "resize_slot_odd"; return out; }
    out.ok = true;
    return out;
}

// Whether a window rectangle covers its monitor's (full screen or borderless): the only state SETRES is asked in. In a
// window, SETRES would shrink the window.
inline bool CoversMonitor(int32_t left, int32_t top, int32_t right, int32_t bottom, int32_t monitorLeft, int32_t monitorTop,
    int32_t monitorRight, int32_t monitorBottom) noexcept
{
    return right > left && bottom > top && left <= monitorLeft && top <= monitorTop && right >= monitorRight
        && bottom >= monitorBottom;
}
}
