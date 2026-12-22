// SceneFeed (V1.8 ue3res.1): Unreal Engine 3's SETRES, asked (ue3_screen.h).
#include "scene_feed/ue3_screen.h"
#include "scene_feed/ue3_policy.h"
#include "single_module.h"
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <thread>

namespace scene_feed::ue3_screen
{
namespace
{
// How long a posted ask may wait for the main thread to take it.
constexpr ULONGLONG kAskTimeoutMs = 5000;
// How often a viewport client that was not found is looked for again.
constexpr ULONGLONG kLookAgainMs = 1000;
// GEngine's members looked through for the game viewport client, and a viewport's for its window handle.
constexpr uintptr_t kEngineBytes = 0x4000;
constexpr uintptr_t kWindowBytes = 0x400;
// UE3 packs its classes to 4 bytes: a pointer member may sit at any 4-byte place (XCOM 2's viewport keeps its window
// handle at +0xB4, gameinputs.9 looked at 8-byte places only and found no client). Members are looked for in 4-byte steps.
constexpr uintptr_t kMemberStep = 4;
constexpr size_t kRanges = 8;

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[600]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE ue3 ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

struct Range
{
    uintptr_t begin = 0, end = 0;
};
struct Route
{
    bool ok = false;
    const char* why = "searching";
    Range code[kRanges], readOnly[kRanges], writable[kRanges];
    size_t codeCount = 0, readOnlyCount = 0, writableCount = 0;
    uintptr_t exec = 0;     // UGameViewportClient::Exec
    uintptr_t engine = 0;   // &GEngine
    uint32_t thisAdjust = 0, viewport = 0, frame = 0, isFullscreen = 0, resize = 0;
};
Route gRoute;                  // written by the search before gSearch becomes 2, read only after
std::atomic<int> gSearch{0};   // 0 not started, 1 searching, 2 done

bool Within(const Range* ranges, size_t count, uintptr_t address, uintptr_t size = 1) noexcept
{
    for (size_t i = 0; i < count; ++i)
        if (address >= ranges[i].begin && address + size <= ranges[i].end && address + size >= address) return true;
    return false;
}

// Committed, readable, and neither a guard page nor no-access, for all of [address, address + size): another thread's
// stack guard page is never touched.
bool Readable(uintptr_t address, uintptr_t size) noexcept
{
    if (!address || address + size < address) return false;
    uintptr_t at = address;
    while (at < address + size) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info))) return false;
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
            | PAGE_EXECUTE_WRITECOPY;
        if (info.State != MEM_COMMIT || !(info.Protect & kReadable) || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (end <= at) return false;
        at = end;
    }
    return true;
}

// How many bytes from `address` (up to `most`) are readable as Readable says.
uintptr_t ReadableExtent(uintptr_t address, uintptr_t most) noexcept
{
    uintptr_t at = address;
    while (at < address + most) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info))) break;
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
            | PAGE_EXECUTE_WRITECOPY;
        if (info.State != MEM_COMMIT || !(info.Protect & kReadable) || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) break;
        const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (end <= at) break;
        at = end;
    }
    return at > address ? (std::min)(at - address, most) : 0;
}

// A pointer from memory already found readable.
bool ReadKnown(uintptr_t address, uintptr_t& out) noexcept
{
    __try {
        out = *reinterpret_cast<const volatile uintptr_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
        return false;
    }
}

bool ReadPointer(uintptr_t address, uintptr_t& out) noexcept
{
    out = 0;
    if (!Readable(address, sizeof(uintptr_t))) return false;
    __try {
        out = *reinterpret_cast<const volatile uintptr_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---------------------------------------------------------------- the route, out of the executable
bool CopyCode(uintptr_t address, uint8_t* out, size_t size) noexcept
{
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(address), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void SearchInto(Route& route) noexcept
{
    const auto image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (!image || dos->e_magic != IMAGE_DOS_SIGNATURE) { route.why = "no_image"; return; }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) { route.why = "no_image"; return; }
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        const Range range{image + section->VirtualAddress, image + section->VirtualAddress + section->Misc.VirtualSize};
        const DWORD traits = section->Characteristics;
        if (traits & IMAGE_SCN_MEM_EXECUTE) { if (route.codeCount < kRanges) route.code[route.codeCount++] = range; }
        else if (traits & IMAGE_SCN_MEM_WRITE) { if (route.writableCount < kRanges) route.writable[route.writableCount++] = range; }
        else if (traits & IMAGE_SCN_MEM_READ) { if (route.readOnlyCount < kRanges) route.readOnly[route.readOnlyCount++] = range; }
    }
    if (!route.codeCount || !route.readOnlyCount) { route.why = "no_sections"; return; }

    // The literal L"SETRES", whole (a NUL before it), once.
    constexpr size_t kNeedle = sizeof(ue3_policy::kSetres);
    uintptr_t literal = 0;
    uint32_t literals = 0;
    for (size_t r = 0; r < route.readOnlyCount; ++r) {
        const Range& range = route.readOnly[r];
        if (!Readable(range.begin, range.end - range.begin)) continue;
        const auto* bytes = reinterpret_cast<const uint8_t*>(range.begin);
        const size_t size = range.end - range.begin;
        for (size_t i = 2; i + kNeedle <= size; i += 2) {
            if (bytes[i] != 'S' || std::memcmp(bytes + i, ue3_policy::kSetres, kNeedle) != 0 || bytes[i - 1] || bytes[i - 2]) continue;
            literal = range.begin + i;
            ++literals;
        }
    }
    if (literals != 1) { route.why = literals ? "literal_ambiguous" : "not_ue3"; return; }

    // The one instruction loading its address: lea r64, [rip + disp32].
    uintptr_t reference = 0;
    uint32_t references = 0;
    for (size_t r = 0; r < route.codeCount; ++r) {
        const Range& range = route.code[r];
        if (!Readable(range.begin, range.end - range.begin)) continue;
        const auto* bytes = reinterpret_cast<const uint8_t*>(range.begin);
        const size_t size = range.end - range.begin;
        for (size_t i = 0; i + 7 <= size; ++i) {
            if ((bytes[i] != 0x48 && bytes[i] != 0x4C) || bytes[i + 1] != 0x8D || (bytes[i + 2] & 0xC7) != 0x05) continue;
            int32_t disp = 0;
            std::memcpy(&disp, bytes + i + 3, sizeof(disp));
            if (range.begin + i + 7 + intptr_t(disp) != literal) continue;
            reference = range.begin + i;
            ++references;
        }
    }
    if (references != 1) { route.why = references ? "reference_ambiguous" : "no_reference"; return; }

    // The function around it, from the executable's unwind table: its primary entry, not a chained part.
    DWORD64 base = 0;
    const PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(DWORD64(reference), &base, nullptr);
    if (!function || base != image) { route.why = "no_function"; return; }
    const uintptr_t begin = image + function->BeginAddress;
    const uint8_t unwindFlags = *reinterpret_cast<const uint8_t*>(image + function->UnwindData) >> 3;
    if (unwindFlags & UNW_FLAG_CHAININFO) { route.why = "chained_function"; return; }
    if (reference < begin || reference >= image + function->EndAddress) { route.why = "no_function"; return; }

    uint8_t prologueBytes[ue3_policy::kPrologueBytes]{}, branchBytes[ue3_policy::kBranchBytes]{};
    const size_t prologueSize = (std::min)(size_t(reference - begin), ue3_policy::kPrologueBytes);
    size_t branchSize = 0;
    for (size_t r = 0; r < route.codeCount; ++r)
        if (Within(&route.code[r], 1, reference)) branchSize = (std::min)(size_t(route.code[r].end - reference), ue3_policy::kBranchBytes);
    if (!CopyCode(begin, prologueBytes, prologueSize) || !CopyCode(reference, branchBytes, branchSize)) { route.why = "unreadable"; return; }
    const ue3_policy::Prologue prologue = ue3_policy::DecodePrologue(prologueBytes, prologueSize);
    if (!prologue.ok) { route.why = prologue.why; return; }
    const ue3_policy::Branch branch = ue3_policy::DecodeSetres(branchBytes, branchSize, prologue.thisRegister);
    if (!branch.ok) { route.why = branch.why; return; }
    const uintptr_t engine = begin + prologue.engineLoad + 7 + intptr_t(prologue.engineDisp);
    if (!Within(route.writable, route.writableCount, engine, sizeof(uintptr_t))) { route.why = "engine_not_data"; return; }

    route.exec = begin;
    route.engine = engine;
    route.thisAdjust = prologue.thisAdjust;
    route.viewport = branch.viewport;
    route.frame = branch.frame;
    route.isFullscreen = branch.isFullscreen;
    route.resize = branch.resize;
    route.ok = true;
    route.why = "";
}

void Search() noexcept
{
    Route route;
    SearchInto(route);
    gRoute = route;
    gSearch.store(2, std::memory_order_release);
    const auto image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (route.ok)
        Log(L"SETRES route found: UGameViewportClient::Exec at exe+0x%llX, GEngine at exe+0x%llX; this is %u into the client, "
            L"Viewport +%u, ViewportFrame +%u, IsFullscreen vtable+0x%X, Resize vtable+0x%X",
            static_cast<unsigned long long>(route.exec - image), static_cast<unsigned long long>(route.engine - image),
            route.thisAdjust, route.viewport, route.frame, route.isFullscreen, route.resize);
    else if (std::strcmp(route.why, "not_ue3") != 0)
        Log(L"no SETRES route (%hs)", route.why);
}

// ---------------------------------------------------------------- the game viewport client, at runtime
struct Client
{
    uintptr_t object = 0, viewport = 0, frame = 0;
};

std::mutex gMutex;
uintptr_t gField = 0;          // the client's member offset in GEngine's object, once found
ULONGLONG gLookedMs = 0;
const char* gWhy = "";
HHOOK gHook = nullptr;
DWORD gThread = 0;
UINT gMessage = 0;
bool gPending = false, gRunning = false;
ULONGLONG gPostedMs = 0;
uint32_t gWidth = 0, gHeight = 0;
HWND gWindow = nullptr;

bool VtableInImage(const Route& route, uintptr_t object) noexcept
{
    uintptr_t table = 0;
    return ReadPointer(object, table) && Within(route.readOnly, route.readOnlyCount, table, sizeof(uintptr_t));
}

// Whether [begin, begin + bytes) holds `value` at a 4-byte place (kMemberStep). The range was found readable (Readable).
bool Holds(uintptr_t begin, uintptr_t bytes, uintptr_t value) noexcept
{
    __try {
        for (uintptr_t at = begin; at + sizeof(uintptr_t) <= begin + bytes; at += kMemberStep)
            if (*reinterpret_cast<const volatile uintptr_t*>(at) == value) return true;
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool HoldsWindow(uintptr_t object, HWND window) noexcept
{
    return Readable(object, kWindowBytes) && Holds(object, kWindowBytes, reinterpret_cast<uintptr_t>(window));
}

// `object`: a UObject the client might be. Its UObject and FExec vtables lie in the executable's read-only data, its
// Viewport and ViewportFrame are objects with vtables there too, and one of them holds the game's window handle.
bool Check(const Route& route, uintptr_t object, HWND window, Client& out) noexcept
{
    if (!object || object % sizeof(uintptr_t) || !Readable(object, route.thisAdjust + route.frame + sizeof(uintptr_t))) return false;
    if (!VtableInImage(route, object) || !VtableInImage(route, object + route.thisAdjust)) return false;
    uintptr_t viewport = 0, frame = 0;
    if (!ReadPointer(object + route.thisAdjust + route.viewport, viewport) || !ReadPointer(object + route.thisAdjust + route.frame, frame)
        || !viewport || !frame || viewport % sizeof(uintptr_t) || frame % sizeof(uintptr_t))
        return false;
    if (!VtableInImage(route, viewport) || !VtableInImage(route, frame)) return false;
    if (!HoldsWindow(viewport, window) && !HoldsWindow(frame, window)) return false;
    out = {object, viewport, frame};
    return true;
}

// Under gMutex.
bool FindLocked(const Route& route, HWND window, Client& out, const char*& why) noexcept
{
    uintptr_t engine = 0;
    if (!ReadPointer(route.engine, engine) || !engine) { why = "no_engine"; return false; }
    if (gField) {
        uintptr_t object = 0;
        if (ReadPointer(engine + gField, object) && Check(route, object, window, out)) return true;
        gField = 0;
    }
    const ULONGLONG now = GetTickCount64();
    if (gLookedMs && now - gLookedMs < kLookAgainMs) { why = "no_viewport_client"; return false; }
    gLookedMs = now;
    uintptr_t found = 0;
    uint32_t candidates = 0;
    Client client{};
    // GEngine's object up to where its memory stops being readable.
    const uintptr_t extent = ReadableExtent(engine, kEngineBytes);
    for (uintptr_t field = kMemberStep; field + sizeof(uintptr_t) <= extent; field += kMemberStep) {
        uintptr_t object = 0;
        if (!ReadKnown(engine + field, object)) break;
        Client candidate{};
        if (!Check(route, object, window, candidate)) continue;
        if (candidates && candidate.object == client.object) continue;   // the same client held twice
        if (candidates++) continue;   // another client: ambiguous (counted, the first one kept)
        found = field;
        client = candidate;
    }
    if (candidates != 1) { why = candidates ? "viewport_client_ambiguous" : "no_viewport_client"; return false; }
    gField = found;
    Log(L"game viewport client found: GEngine member +0x%llX, its viewport holds the game's window",
        static_cast<unsigned long long>(found));
    out = client;
    return true;
}

bool CoversItsMonitor(HWND window, RECT& rect, RECT& monitor) noexcept
{
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetWindowRect(window, &rect) || !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info)) return false;
    monitor = info.rcMonitor;
    return ue3_policy::CoversMonitor(rect.left, rect.top, rect.right, rect.bottom, monitor.left, monitor.top, monitor.right, monitor.bottom);
}

// On the main thread: the viewport's full-screen state, then Resize as SETRES calls it. Only in full screen.
using IsFullscreenFn = UINT (*)(void* self);
using ResizeFn = void (*)(void* self, UINT width, UINT height, UINT fullscreen, INT borderless, INT x, INT y);
const char* CallResize(const Route& route, const Client& client, uint32_t width, uint32_t height) noexcept
{
    uintptr_t viewportTable = 0, frameTable = 0, isFullscreen = 0, resize = 0;
    if (!ReadPointer(client.viewport, viewportTable) || !ReadPointer(client.frame, frameTable)
        || !ReadPointer(viewportTable + route.isFullscreen, isFullscreen) || !ReadPointer(frameTable + route.resize, resize))
        return "unreadable";
    if (!Within(route.code, route.codeCount, isFullscreen) || !Within(route.code, route.codeCount, resize)) return "call_not_code";
    __try {
        if (!reinterpret_cast<IsFullscreenFn>(isFullscreen)(reinterpret_cast<void*>(client.viewport))) return "not_full_screen";
        reinterpret_cast<ResizeFn>(resize)(reinterpret_cast<void*>(client.frame), width, height, 1u, -1, -1, -1);
        return "";
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "fault";
    }
}

// Under gMutex.
void UnhookLocked() noexcept
{
    if (gHook) UnhookWindowsHookEx(gHook);
    gHook = nullptr;
    gThread = 0;
    gPending = false;
}

LRESULT CALLBACK GetMessageHook(int code, WPARAM wParam, LPARAM lParam) noexcept
{
    HHOOK hook = nullptr;
    bool ours = false;
    uint32_t width = 0, height = 0;
    HWND window = nullptr;
    {
        std::lock_guard lock(gMutex);
        hook = gHook;
        MSG* message = reinterpret_cast<MSG*>(lParam);
        if (code == HC_ACTION && wParam == PM_REMOVE && message && gMessage && message->message == gMessage && gPending) {
            message->message = WM_NULL;   // the game's window sees nothing of it
            ours = true;
            width = gWidth;
            height = gHeight;
            window = gWindow;
            gPending = false;
            gRunning = true;
        }
    }
    const LRESULT result = CallNextHookEx(hook, code, wParam, lParam);
    if (!ours) return result;

    // The client found again here, then nothing held across the engine's call (it may wait for its render thread).
    const Route& route = gRoute;
    Client client{};
    const char* why = "";
    bool found = false;
    {
        std::lock_guard lock(gMutex);
        found = FindLocked(route, window, client, why);
    }
    RECT before{}, after{}, monitor{};
    const bool covered = CoversItsMonitor(window, before, monitor);
    if (found && !covered) why = "windowed";
    else if (found) why = CallResize(route, client, width, height);
    // Full screen on the bridge is emulated: a resize that left the window smaller than its monitor is put back over it.
    bool putBack = false;
    if (found && covered && !*why && !CoversItsMonitor(window, after, monitor)) {
        putBack = SetWindowPos(window, nullptr, monitor.left, monitor.top, monitor.right - monitor.left, monitor.bottom - monitor.top,
            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE) != FALSE;
    }
    {
        std::lock_guard lock(gMutex);
        gWhy = why;
        gRunning = false;
        UnhookLocked();
    }
    Log(L"SETRES %ux%u on the main thread (thread %lu): %hs%hs", width, height, GetCurrentThreadId(), *why ? why : "Resize called",
        putBack ? "; the window was put back over its monitor" : "");
    return result;
}
}

bool Detect() noexcept
{
    int expected = 0;
    if (gSearch.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        try {
            std::thread(&Search).detach();
        } catch (...) {
            gRoute.why = "no_thread";
            gSearch.store(2, std::memory_order_release);
        }
    }
    return Detected();
}

bool Detected() noexcept
{
    return gSearch.load(std::memory_order_acquire) == 2 && gRoute.ok;
}

bool Askable(HWND window, const char*& why) noexcept
{
    if (gSearch.load(std::memory_order_acquire) != 2) { why = "searching"; return false; }
    if (!gRoute.ok) { why = gRoute.why; return false; }
    if (!window || !IsWindow(window)) { why = "no_window"; return false; }
    RECT rect{}, monitor{};
    if (!CoversItsMonitor(window, rect, monitor)) { why = "windowed"; return false; }
    std::lock_guard lock(gMutex);
    if (gRunning) return true;
    Client client{};
    return FindLocked(gRoute, window, client, why);
}

bool Ask(HWND window, uint32_t width, uint32_t height) noexcept
{
    if (!Detected() || !window || !width || !height) return false;
    const DWORD thread = GetWindowThreadProcessId(window, nullptr);
    std::lock_guard lock(gMutex);
    if (!thread) { gWhy = "no_window_thread"; return false; }
    if (gPending || gRunning) return false;
    if (!gMessage) gMessage = RegisterWindowMessageW(L"RTXMFG.SceneFeed.Ue3Resolution");
    if (!gMessage) { gWhy = "no_message"; return false; }
    if (gHook && gThread != thread) UnhookLocked();
    if (!gHook) {
        gHook = SetWindowsHookExW(WH_GETMESSAGE, &GetMessageHook, nullptr, thread);
        gThread = gHook ? thread : 0;
    }
    if (!gHook) { gWhy = "hook_refused"; return false; }
    gWidth = width;
    gHeight = height;
    gWindow = window;
    gPending = true;
    gPostedMs = GetTickCount64();
    if (!PostMessageW(window, gMessage, 0, 0)) {
        UnhookLocked();
        gWhy = "post_failed";
        return false;
    }
    gWhy = "asking";
    Log(L"asking the main thread (thread %lu) for SETRES %ux%u", thread, width, height);
    return true;
}

bool Busy() noexcept
{
    std::lock_guard lock(gMutex);
    if (gRunning) return true;
    if (!gPending) return false;
    if (GetTickCount64() - gPostedMs < kAskTimeoutMs) return true;
    UnhookLocked();
    gWhy = "no_message_loop";
    Log(L"the main thread did not take the ask within %llu ms: given up", static_cast<unsigned long long>(kAskTimeoutMs));
    return false;
}

const char* LastWhy() noexcept
{
    std::lock_guard lock(gMutex);
    return gWhy;
}
}
