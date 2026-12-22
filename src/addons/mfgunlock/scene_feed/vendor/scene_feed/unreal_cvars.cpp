// SceneFeed live: Unreal Engine's console variables, set by the mod while the game runs (unreal_cvars.h).
#include "scene_feed/unreal_cvars.h"
#include "scene_feed/live_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <iterator>

namespace scene_feed::unreal_cvars
{
namespace
{
constexpr size_t kVariables = 3;
constexpr size_t kScreenPercentage = 0, kUpsampling = 1, kPreferCompute = 2;
constexpr uint32_t kCandidates = 16;   // name buffers looked at, per variable
constexpr uint32_t kObjects = 4;       // map entries looked at, per variable
constexpr size_t kObjectBytes = 256;   // of an object, read to find its value pair
constexpr size_t kHelpOffset = 8, kValueFrom = 24;   // past the vtable, and past the help text's FString
constexpr ULONGLONG kApplyMs = 1000;
constexpr int kNotAsked = 0, kSearching = 1, kFound = 2, kNotFound = 3;

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[700]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE unreal ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

struct Variable
{
    const wchar_t* name;
    bool isFloat;
    uintptr_t value = 0;     // its two copies (TConsoleVariableData), once found
    uintptr_t object = 0, entry = 0, nameBuffer = 0;
    uint8_t header[kValueFrom]{}; // vtable and help FString at discovery
    live_policy::ConsoleOverride control{};
};
// Under gLock once the search published them.
Variable gVariables[kVariables] = {{L"r.ScreenPercentage", true}, {L"r.TemporalAA.Upsampling", false},
    {L"r.PostProcessing.PreferCompute", false}};
SRWLOCK gLock = SRWLOCK_INIT;
std::atomic<int> gState{kNotAsked};
std::atomic<const char*> gWhy{""};
std::atomic<ULONGLONG> gAppliedMs{0};
std::atomic<bool> gRequested{false};
// Under gLock.
float gLastPercent = 0.0f;
bool gOn = false;
uint32_t gSetBacks = 0;

// ---- reading memory the game may change or let go of meanwhile
bool CopyGuarded(void* to, const void* from, size_t size) noexcept
{
    __try {
        std::memcpy(to, from, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Only update a stable pair on the same private, writable page. Never overwrite a game
// change made between sampling and publication, or expose a half-updated pair.
bool ExchangePair(uintptr_t at, uint32_t expected, uint32_t wanted) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    if (!at || (at & 7) || VirtualQuery(reinterpret_cast<const void*>(at), &memory, sizeof(memory)) != sizeof(memory)
        || memory.State != MEM_COMMIT || memory.Type != MEM_PRIVATE || memory.Protect != PAGE_READWRITE
        || memory.RegionSize < 8 || at - uintptr_t(memory.BaseAddress) > memory.RegionSize - 8)
        return false;
    __try {
        auto* const pair = reinterpret_cast<volatile LONG64*>(at);
        const auto before = LONG64(uint64_t(expected) | (uint64_t(expected) << 32));
        const auto after = LONG64(uint64_t(wanted) | (uint64_t(wanted) << 32));
        return InterlockedCompareExchange64(pair, after, before) == before && *pair == after;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// How many of `want` bytes from `address` on lie in one committed readable region (0: none).
size_t ReadableBytes(uintptr_t address, size_t want) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    if (!address || VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)) return 0;
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
        | PAGE_EXECUTE_WRITECOPY;
    if (memory.State != MEM_COMMIT || !(memory.Protect & readable) || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return 0;
    const uintptr_t end = uintptr_t(memory.BaseAddress) + memory.RegionSize;
    return end > address ? (end - address < want ? size_t(end - address) : want) : 0;
}

bool InModule(uint64_t address) noexcept
{
    HMODULE module = nullptr;
    return address && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(uintptr_t(address)), &module) && module;
}

// ---- the search
struct NameScan
{
    uint64_t head[kVariables]{};   // each name's first four characters, as one word
    size_t bytes[kVariables]{};    // each name with its terminating zero
    uintptr_t found[kVariables][kCandidates]{};
    uint32_t count[kVariables]{};
};

// FString buffers come from the engine's allocator, 8-byte aligned at least.
void ScanNames(const uint8_t* begin, const uint8_t* end, NameScan& scan) noexcept
{
    for (const uint8_t* at = begin; at + 8 <= end; at += 8)
    {
        uint64_t word = 0;
        std::memcpy(&word, at, sizeof(word));
        for (size_t index = 0; index < kVariables; ++index)
        {
            if (word != scan.head[index] || scan.count[index] >= kCandidates || at + scan.bytes[index] > end) continue;
            if (!std::memcmp(at, gVariables[index].name, scan.bytes[index])) scan.found[index][scan.count[index]++] = uintptr_t(at);
        }
    }
}

bool ScanNamesGuarded(const uint8_t* begin, const uint8_t* end, NameScan& scan) noexcept
{
    __try {
        ScanNames(begin, end, scan);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct EntryScan
{
    const NameScan* names = nullptr;
    uint64_t low = ~uint64_t(0), high = 0;   // the name buffers' range: a quick first test of each word
    int32_t length[kVariables]{};            // each name's length with its zero, as the map's FString holds it
    uint64_t objects[kVariables][kObjects]{};
    uintptr_t locations[kVariables][kObjects]{}, buffers[kVariables][kObjects]{};
    uint32_t count[kVariables]{};
};

void ScanEntries(const uint8_t* begin, const uint8_t* end, EntryScan& scan) noexcept
{
    for (const uint8_t* at = begin; at + sizeof(live_policy::ConsoleMapEntry) <= end; at += 8)
    {
        uint64_t word = 0;
        std::memcpy(&word, at, sizeof(word));
        if (word < scan.low || word > scan.high) continue;
        live_policy::ConsoleMapEntry entry;
        std::memcpy(&entry, at, sizeof(entry));
        for (size_t index = 0; index < kVariables; ++index)
            for (uint32_t candidate = 0; candidate < scan.names->count[index]; ++candidate)
                if (live_policy::ConsoleEntryOf(entry, scan.names->found[index][candidate], scan.length[index])) {
                    uint32_t slot = 0;
                    while (slot < scan.count[index] && scan.objects[index][slot] != entry.object) ++slot;
                    if (slot != scan.count[index] || slot == kObjects) continue;
                    scan.locations[index][slot] = uintptr_t(at);
                    scan.buffers[index][slot] = uintptr_t(entry.name);
                    scan.objects[index][slot] = entry.object;
                    ++scan.count[index];
                }
    }
}

bool ScanEntriesGuarded(const uint8_t* begin, const uint8_t* end, EntryScan& scan) noexcept
{
    __try {
        ScanEntries(begin, end, scan);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Every committed private read-write region (the heap's), nothing write-combined or uncached, handed to `visit`.
template <class Visit>
void Regions(Visit visit) noexcept
{
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    uintptr_t at = uintptr_t(system.lpMinimumApplicationAddress);
    const uintptr_t last = uintptr_t(system.lpMaximumApplicationAddress);
    MEMORY_BASIC_INFORMATION memory{};
    while (at < last && VirtualQuery(reinterpret_cast<const void*>(at), &memory, sizeof(memory)) == sizeof(memory))
    {
        const uintptr_t base = uintptr_t(memory.BaseAddress), size = memory.RegionSize;
        if (memory.State == MEM_COMMIT && memory.Type == MEM_PRIVATE && (memory.Protect & 0xFF) == PAGE_READWRITE
            && !(memory.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)))
            visit(reinterpret_cast<const uint8_t*>(base), reinterpret_cast<const uint8_t*>(base + size));
        if (!size || base + size <= at) break;
        at = base + size;
    }
}

// An FConsoleVariable's first bytes, read into `copy`, when it looks like one: its vtable in a loaded module and its
// help text a readable FString ending in its zero. Returns how many bytes were read (0: not one).
size_t ObjectOf(uint64_t object, uint8_t (&copy)[kObjectBytes]) noexcept
{
    const size_t size = ReadableBytes(uintptr_t(object), kObjectBytes);
    if (size < kValueFrom + 8 || !CopyGuarded(copy, reinterpret_cast<const void*>(uintptr_t(object)), size)) return 0;
    uint64_t vtable = 0, help = 0;
    int32_t length = 0, capacity = 0;
    std::memcpy(&vtable, copy, sizeof(vtable));
    std::memcpy(&help, copy + kHelpOffset, sizeof(help));
    std::memcpy(&length, copy + kHelpOffset + 8, sizeof(length));
    std::memcpy(&capacity, copy + kHelpOffset + 12, sizeof(capacity));
    if (!InModule(vtable) || !help || length < 2 || length > 8192 || capacity < length) return 0;
    const uintptr_t last = uintptr_t(help) + uintptr_t(length - 1) * sizeof(wchar_t);
    wchar_t end = 1;
    if (ReadableBytes(last, sizeof(end)) < sizeof(end) || !CopyGuarded(&end, reinterpret_cast<const void*>(last), sizeof(end))
        || end != 0)
        return 0;
    return size;
}

void Finish(const char* why, ULONGLONG began, uint64_t scanned, const NameScan& names, const EntryScan& entries) noexcept
{
    gWhy.store(why, std::memory_order_release);
    gState.store(kNotFound, std::memory_order_release);
    Log(L"console variables not found (%hs) after %.1f s over %.2f GB: name buffers %u/%u/%u, map entries %u/%u/%u; the menu "
        L"asks the player for the screen percentage instead", why, double(GetTickCount64() - began) / 1000.0,
        double(scanned) / double(1ull << 30), names.count[kScreenPercentage], names.count[kUpsampling], names.count[kPreferCompute],
        entries.count[kScreenPercentage], entries.count[kUpsampling], entries.count[kPreferCompute]);
}

DWORD WINAPI Search(LPVOID) noexcept
{
    const ULONGLONG began = GetTickCount64();
    NameScan names;
    EntryScan entries;
    entries.names = &names;
    for (size_t index = 0; index < kVariables; ++index)
    {
        const size_t characters = wcslen(gVariables[index].name);
        names.bytes[index] = (characters + 1) * sizeof(wchar_t);
        std::memcpy(&names.head[index], gVariables[index].name, sizeof(names.head[index]));
        entries.length[index] = int32_t(characters + 1);
    }
    uint64_t scanned = 0;
    uint32_t faults = 0;
    Regions([&](const uint8_t* begin, const uint8_t* end) {
        scanned += uint64_t(end - begin);
        if (!ScanNamesGuarded(begin, end, names)) ++faults;
    });
    if (!names.count[kScreenPercentage] || !names.count[kUpsampling])
    {
        Finish("no_name", began, scanned, names, entries);
        return 0;
    }
    for (size_t index = 0; index < kVariables; ++index)
        for (uint32_t candidate = 0; candidate < names.count[index]; ++candidate)
        {
            const uint64_t at = names.found[index][candidate];
            if (at < entries.low) entries.low = at;
            if (at > entries.high) entries.high = at;
        }
    Regions([&](const uint8_t* begin, const uint8_t* end) {
        if (!ScanEntriesGuarded(begin, end, entries)) ++faults;
    });

    // r.ScreenPercentage's value shows where the pair lies in the class; the int variables keep theirs there too.
    uintptr_t values[kVariables]{}, objects[kVariables]{}, locations[kVariables]{}, buffers[kVariables]{};
    uint8_t headers[kVariables][kValueFrom]{};
    uint32_t current[kVariables]{};
    int offset = -1;
    for (size_t index = 0; index < kVariables; ++index) {
        if (names.count[index] == kCandidates || entries.count[index] == kObjects) {
            Finish("candidate_limit", began, scanned, names, entries);
            return 0;
        }
    }
    for (uint32_t candidate = 0; candidate < entries.count[kScreenPercentage]; ++candidate)
    {
        uint8_t copy[kObjectBytes]{};
        const uint64_t object = entries.objects[kScreenPercentage][candidate];
        const size_t size = ObjectOf(object, copy);
        if (!size) continue;
        const int at = live_policy::ValuePairOffset(copy, size, kValueFrom, 1.0f, 400.0f);
        if (at < 0) continue;
        if (offset >= 0) {
            Finish("ambiguous_screen_percentage", began, scanned, names, entries);
            return 0;
        }
        offset = at;
        objects[kScreenPercentage] = uintptr_t(object);
        locations[kScreenPercentage] = entries.locations[kScreenPercentage][candidate];
        buffers[kScreenPercentage] = entries.buffers[kScreenPercentage][candidate];
        std::memcpy(headers[kScreenPercentage], copy, kValueFrom);
        values[kScreenPercentage] = uintptr_t(object) + size_t(at);
        std::memcpy(&current[kScreenPercentage], copy + at, sizeof(uint32_t));
    }
    if (offset < 0) {
        Finish("no_screen_percentage_value", began, scanned, names, entries);
        return 0;
    }
    for (const size_t index : {kUpsampling, kPreferCompute})
        for (uint32_t candidate = 0; candidate < entries.count[index]; ++candidate)
        {
            uint8_t copy[kObjectBytes]{};
            const uint64_t object = entries.objects[index][candidate];
            const size_t size = ObjectOf(object, copy);
            int32_t value = 0;
            if (!size || !live_policy::IntPairAt(copy, size, size_t(offset), 0, 1, value)) continue;
            if (values[index] || objects[kScreenPercentage] == object || (index == kPreferCompute && objects[kUpsampling] == object)) {
                Finish("ambiguous_integer_variable", began, scanned, names, entries);
                return 0;
            }
            objects[index] = uintptr_t(object);
            locations[index] = entries.locations[index][candidate];
            buffers[index] = entries.buffers[index][candidate];
            std::memcpy(headers[index], copy, kValueFrom);
            values[index] = uintptr_t(object) + size_t(offset);
            current[index] = uint32_t(value);
        }
    if (!values[kUpsampling]) {
        Finish("no_upsampling_value", began, scanned, names, entries);
        return 0;
    }

    AcquireSRWLockExclusive(&gLock);
    for (size_t index = 0; index < kVariables; ++index) {
        auto& variable = gVariables[index];
        variable.value = values[index];
        variable.object = objects[index];
        variable.entry = locations[index];
        variable.nameBuffer = buffers[index];
        std::memcpy(variable.header, headers[index], kValueFrom);
    }
    std::memcpy(&gLastPercent, &current[kScreenPercentage], sizeof(gLastPercent));
    const float percent = gLastPercent;
    ReleaseSRWLockExclusive(&gLock);
    gState.store(kFound, std::memory_order_release);
    Log(L"console variables found after %.1f s over %.2f GB (%u faults): r.ScreenPercentage=%.3f r.TemporalAA.Upsampling=%u "
        L"r.PostProcessing.PreferCompute=%ls, each value pair at +%d of its object",
        double(GetTickCount64() - began) / 1000.0, double(scanned) / double(1ull << 30), faults, double(percent),
        current[kUpsampling], values[kPreferCompute] ? (current[kPreferCompute] ? L"1" : L"0") : L"not found", offset);
    return 0;
}

void FormatValue(const Variable& variable, uint32_t bits, wchar_t* text, size_t count) noexcept
{
    if (variable.isFloat) {
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        swprintf_s(text, count, L"%.3f", double(value));
    } else
        swprintf_s(text, count, L"%u", bits);
}
// The engine can rebuild the map or destroy a variable before the feed is detached.
// Recheck the name, map entry, object header and pair at each update, including restoration.
bool Update(Variable& variable, bool on, uint32_t wanted) noexcept
{
    if (!variable.value || (!on && !variable.control.owned)) return true;
    const size_t length = wcslen(variable.name) + 1;
    wchar_t name[64]{};
    live_policy::ConsoleMapEntry entry{};
    uint8_t copy[kObjectBytes]{};
    if (length > std::size(name) || ReadableBytes(variable.entry, sizeof(entry)) != sizeof(entry)
        || !CopyGuarded(&entry, reinterpret_cast<const void*>(variable.entry), sizeof(entry))
        || entry.object != variable.object || !live_policy::ConsoleEntryOf(entry, variable.nameBuffer, int32_t(length))
        || ReadableBytes(uintptr_t(entry.name), length * sizeof(wchar_t)) != length * sizeof(wchar_t)
        || !CopyGuarded(name, reinterpret_cast<const void*>(uintptr_t(entry.name)), length * sizeof(wchar_t))
        || std::memcmp(variable.name, name, length * sizeof(wchar_t)) != 0)
        return false;
    const size_t offset = variable.value - variable.object;
    const size_t size = ObjectOf(variable.object, copy);
    if (size < 8 || offset > size - 8 || std::memcmp(variable.header, copy, kValueFrom)) return false;
    uint32_t current = 0;
    std::memcpy(&current, copy + offset, sizeof(current));
    if (variable.isFloat) {
        if (live_policy::ValuePairOffset(copy, size, kValueFrom, 1.0f, 400.0f) != int(offset)) return false;
        std::memcpy(&gLastPercent, &current, sizeof(gLastPercent));
    } else {
        int32_t value = 0;
        if (!live_policy::IntPairAt(copy, size, offset, 0, 1, value)) return false;
    }
    if (on && variable.control.owned && current != variable.control.applied && ++gSetBacks <= 3) {
        wchar_t ours[24]{}, theirs[24]{};
        FormatValue(variable, variable.control.applied, ours, std::size(ours));
        FormatValue(variable, current, theirs, std::size(theirs));
        Log(L"%ls changed in the game (%ls -> %ls), keeping its new value for restoration", variable.name, ours, theirs);
    }
    return variable.control.Update(on, current, wanted, [&](uint32_t expected, uint32_t desired) {
        if (!ExchangePair(variable.value, expected, desired)) return false;
        if (variable.isFloat) std::memcpy(&gLastPercent, &desired, sizeof(gLastPercent));
        return true;
    });
}
} // namespace

void Find() noexcept
{
    int expected = kNotAsked;
    if (!gState.compare_exchange_strong(expected, kSearching, std::memory_order_acq_rel)) return;
    const HANDLE thread = CreateThread(nullptr, 256 * 1024, &Search, nullptr, 0, nullptr);
    if (!thread) {
        gWhy.store("thread", std::memory_order_release);
        gState.store(kNotFound, std::memory_order_release);
        return;
    }
    SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(thread);
    Log(L"looking for the engine's console variables (r.ScreenPercentage, r.TemporalAA.Upsampling, "
        L"r.PostProcessing.PreferCompute) on a thread of the mod's own");
}

void Want(bool on, float screenPercentage) noexcept
{
    if (gState.load(std::memory_order_acquire) != kFound) return;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG last = gAppliedMs.load(std::memory_order_relaxed);
    if (last && now - last < kApplyMs && on == gRequested.load(std::memory_order_relaxed)) return;
    gRequested.store(on, std::memory_order_relaxed);
    gAppliedMs.store(now, std::memory_order_relaxed);
    float percent = screenPercentage;
    if (!(percent >= 10.0f && percent <= 400.0f)) percent = 100.0f;
    uint32_t wanted[kVariables]{};
    std::memcpy(&wanted[kScreenPercentage], &percent, sizeof(uint32_t));
    wanted[kUpsampling] = 1;
    wanted[kPreferCompute] = 1;

    AcquireSRWLockExclusive(&gLock);
    bool complete = true;
    for (size_t index = 0; index < kVariables; ++index) {
        if (!Update(gVariables[index], on, wanted[index])) {
            complete = false;
            if (on) break;
        }
    }
    if (on && !complete) {
        // If only part of the group was accepted, put back every value we still own.
        for (Variable& variable : gVariables) Update(variable, false, 0);
    }
    const bool applied = on && complete;
    const bool changed = applied != gOn;
    gOn = applied;
    const bool refused = !complete && !*gWhy.load(std::memory_order_acquire);
    gWhy.store(complete ? "" : "console_variable_changed", std::memory_order_release);
    ReleaseSRWLockExclusive(&gLock);
    if (refused) Log(L"console variable update refused: ownership, layout or current value changed");
    if (changed && complete) {
        if (applied) Log(L"set: r.ScreenPercentage=%.3f, temporal upsampling in compute where available", double(percent));
        else Log(L"released console variable overrides");
    }
}

Status Snapshot() noexcept
{
    Status out;
    const int state = gState.load(std::memory_order_acquire);
    out.searching = state == kSearching;
    out.why = gWhy.load(std::memory_order_acquire);
    out.found = state == kFound && !*out.why;
    AcquireSRWLockShared(&gLock);
    out.screenPercentage = gLastPercent;
    out.on = gOn;
    out.setBacks = gSetBacks;
    ReleaseSRWLockShared(&gLock);
    return out;
}

void Describe(char* text, size_t count) noexcept
{
    const Status status = Snapshot();
    const char* const state = status.found ? "found" : status.searching ? "searching" : *status.why ? "not_found" : "not_asked";
    snprintf(text, count, "unreal cvars=%s%s%s screen_percentage=%.3f ours=%d set_backs=%u", state,
        !status.found && *status.why ? ":" : "", !status.found && *status.why ? status.why : "", double(status.screenPercentage),
        int(status.on), status.setBacks);
}
}
