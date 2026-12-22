// SceneFeed live: FromSoftware's CS engine asked for a resolution (fromsoft_screen.h).
#include "scene_feed/fromsoft_screen.h"
#include "scene_feed/fromsoft_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>

namespace scene_feed::fromsoft_screen
{
namespace
{
namespace fp = fromsoft_policy;
constexpr char kWindowClass[] = ".?AVCSWindowImp@CS@@";   // the RTTI type name, with its terminating zero (sizeof)
constexpr size_t kObjectBytes = 0x300;   // of the window object, read to find its screen settings (Elden Ring: 0x6C, 0xD0)
constexpr ULONGLONG kLookMs = 500;       // between looks for a window object that was not found (or was lost)
constexpr uint32_t kMaxObjects = 4;      // distinct objects of the class kept from a look (one is wanted)

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[760]{};   // single_module keeps 768 characters of a line, its time stamp included
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE fromsoft ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

// ---- reading and writing memory the game may change or let go of meanwhile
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

bool WriteGuarded(uintptr_t at, int32_t value) noexcept
{
    __try {
        *reinterpret_cast<volatile int32_t*>(at) = value;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// fromsoftres.4: a width and height as one aligned 8-byte store (`at` 8-byte aligned), which the engine's update, reading
// the pair as one 8-byte value (0x140E95E30), sees either all old or all new. fromsoftres.5: the current struct's pairs
// are only 4-byte aligned (+0x74); x64 stores those too, and the engine only compares them.
bool WritePairGuarded(uintptr_t at, int32_t width, int32_t height) noexcept
{
    __try {
        *reinterpret_cast<volatile uint64_t*>(at) = uint64_t(uint32_t(width)) | (uint64_t(uint32_t(height)) << 32);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The committed, readable region holding `address` (no guard page): its bounds, or false.
bool ReadableRegion(uintptr_t address, uintptr_t& begin, uintptr_t& end) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    if (!address || VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)) return false;
    begin = uintptr_t(memory.BaseAddress);
    end = begin + memory.RegionSize;
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
        | PAGE_EXECUTE_WRITECOPY;
    return memory.State == MEM_COMMIT && (memory.Protect & readable) && !(memory.Protect & (PAGE_GUARD | PAGE_NOACCESS));
}

// ---- the game's executable as mapped: its read-only data (RTTI locators, vtables) and its writable data (RTTI type
// descriptors, globals)
struct Image
{
    const uint8_t* base = nullptr;
    using Part = fp::ImagePart;
    Part parts[40];
    size_t count = 0;
};

bool ReadImage(Image& image) noexcept
{
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections && image.count < std::size(image.parts); ++index, ++section) {
        const DWORD flags = section->Characteristics;
        Image::Part& part = image.parts[image.count++];
        part.begin = base + section->VirtualAddress;
        part.size = section->Misc.VirtualSize ? section->Misc.VirtualSize : section->SizeOfRawData;
        part.readOnly = (flags & IMAGE_SCN_MEM_READ) && !(flags & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE));
        part.writable = (flags & IMAGE_SCN_MEM_WRITE) && !(flags & IMAGE_SCN_MEM_EXECUTE);
    }
    image.base = base;
    return image.count != 0;
}

// The class's vtable from its RTTI (fromsoft_policy.h FindClassVtable): the type descriptor in writable data, the
// complete object locator that names it and the vtable after a pointer to the locator in read-only data.
bool FindVtableGuarded(const Image& image, fp::ClassVtable& found) noexcept
{
    __try {
        found = fp::FindClassVtable(image.base, image.parts, image.count, kWindowClass, sizeof(kWindowClass));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        found.vtable = 0;
        found.why = "fault";
        return false;
    }
}

// The objects of the class the executable's globals point to (an FD4 singleton is one such pointer): every 8-byte value in
// its writable data that could be an allocation (8-byte aligned) and leads to the vtable. Regions are asked about once
// each (the last few kept), so no guard page is ever touched.
struct ObjectScan
{
    uintptr_t vtable = 0;
    uintptr_t found[kMaxObjects]{};
    uint32_t count = 0;      // distinct objects (more than kMaxObjects are counted, not kept)
    uint64_t pointers = 0;   // values looked at
};

void ScanObjects(const Image& image, ObjectScan& scan) noexcept
{
    struct Region { uintptr_t begin = 0, end = 0; bool readable = false; } regions[16];
    uint32_t next = 0;
    for (size_t index = 0; index < image.count; ++index) {
        const Image::Part& part = image.parts[index];
        if (!part.writable) continue;
        for (size_t at = 0; at + 8 <= part.size; at += 8) {
            uint64_t value = 0;
            std::memcpy(&value, part.begin + at, sizeof(value));
            if ((value & 0x7) || value < 0x10000 || value > 0x7FFFFFFFFFF0ull) continue;
            bool known = false, readable = false;
            for (const Region& region : regions)
                if (value >= region.begin && value + 8 <= region.end) { known = true; readable = region.readable; break; }
            if (!known) {
                Region region;
                region.readable = ReadableRegion(uintptr_t(value), region.begin, region.end);
                if (!region.end) continue;
                regions[next++ % std::size(regions)] = region;
                readable = region.readable && value + 8 <= region.end;
            }
            if (!readable) continue;
            ++scan.pointers;
            uint64_t first = 0;
            if (!CopyGuarded(&first, reinterpret_cast<const void*>(uintptr_t(value)), sizeof(first)) || first != scan.vtable) continue;
            bool seen = false;
            for (uint32_t kept = 0; kept < scan.count && kept < kMaxObjects; ++kept) seen = seen || scan.found[kept] == uintptr_t(value);
            if (seen) continue;
            if (scan.count < kMaxObjects) scan.found[scan.count] = uintptr_t(value);
            ++scan.count;
        }
    }
}

bool ScanObjectsGuarded(const Image& image, ObjectScan& scan) noexcept
{
    __try {
        ScanObjects(image, scan);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The first kObjectBytes of the object (fewer where its region ends sooner).
size_t ReadObject(uintptr_t object, uint8_t* bytes) noexcept
{
    uintptr_t begin = 0, end = 0;
    if (!ReadableRegion(object, begin, end)) return 0;
    const size_t size = end - object < kObjectBytes ? size_t(end - object) : kObjectBytes;
    return CopyGuarded(bytes, reinterpret_cast<const void*>(object), size) ? size : 0;
}

// fromsoftres.3: `bytes` of the game's memory at `address`, all inside one committed, readable region (the engine's
// size lists, which it frees and builds again at every change of the screen settings).
bool ReadGuarded(uint64_t address, void* to, size_t bytes) noexcept
{
    uintptr_t begin = 0, end = 0;
    if (!address || !bytes || address > UINT64_MAX - bytes || !ReadableRegion(uintptr_t(address), begin, end)
        || address + bytes > uint64_t(end))
        return false;
    return CopyGuarded(to, reinterpret_cast<const void*>(uintptr_t(address)), bytes);
}

// ---- state: Askable and Ask run on the presenting thread, under gMutex
std::mutex gMutex;
std::once_flag gDetectOnce;
std::atomic<uintptr_t> gVtable{0};
uintptr_t gWindow = 0;   // the window object the scan found, kept while it starts with the class's vtable
uintptr_t gObject = 0;   // the same once its screen settings are found too
fp::Found gFound;
uint32_t gAskedWidth = 0, gAskedHeight = 0;
ULONGLONG gLookedMs = 0;
bool gLoggedFound = false;
std::atomic<const char*> gWhy{""};
std::atomic<int32_t> gMode{-1};
// fromsoftres.3: the engine's size lists, read at Askable, and what was last logged of them. fromsoftres.4: read once,
// again when the screen mode changes and every kListsMs (the display's modes rarely change; fromsoftres.3 read them
// every second), every kListsRetryMs while not found.
constexpr ULONGLONG kListsMs = 30000;
constexpr ULONGLONG kListsRetryMs = 5000;
fp::SizeLists gLists;
ULONGLONG gListsMs = 0;
int32_t gListsMode = -1;
uint32_t gListsSlowLogs = 0;
uint64_t gListsLogged = 0;
uint32_t gListsLogs = 0;
// fromsoftres.3: the last ask, read back kReadBackMs after it.
constexpr ULONGLONG kReadBackMs[] = {100, 1000, 3000};
struct PendingAsk
{
    bool on = false;
    ULONGLONG at = 0;
    int32_t mode = -1, width = 0, height = 0, oldWidth = 0, oldHeight = 0;
    uint32_t step = 0;
};
PendingAsk gPending;
// fromsoftres.5: the player's own resolution, read before an ask of ours replaced it; `held`: put back in the engine's
// structs while the game still renders at the size asked (gAskedWidth x gAskedHeight).
constexpr ULONGLONG kPutBackMs = 1000;     // after the ask: the engine's resize is over by then
constexpr ULONGLONG kReturnedMs = 10000;   // a return to the player's size sooner after it is not the player's doing
struct PlayerSize
{
    int32_t mode = -1, width = 0, height = 0;
    bool held = false;
    ULONGLONG heldAt = 0;
};
PlayerSize gPlayer;
bool gOurs = false;                      // the structs hold a size asked here
bool gReturned = false;                  // TakeReturned
std::atomic<bool> gHeld{false};          // gPlayer.held, for GiveBack's early way out
void HoldLocked(bool held) noexcept
{
    gPlayer.held = held;
    gHeld = held;
    if (held) gPlayer.heldAt = GetTickCount64();
}

void Fail(const char* why, const char*& out) noexcept
{
    gWhy = why;
    out = why;
}

// The sizes of `list` as text ("1280x720 1920x1080 ..."), cut short with "..." where `count` characters end.
void SizesText(const fp::SizeList& list, wchar_t* text, size_t count) noexcept
{
    if (!count) return;
    text[0] = L'\0';
    size_t used = 0;
    for (uint32_t index = 0; index < list.count; ++index) {
        wchar_t size[32]{};
        const int length = swprintf_s(size, L"%s%ux%u", index ? L" " : L"", list.sizes[2 * index], list.sizes[2 * index + 1]);
        if (length <= 0) break;
        if (used + size_t(length) + 4 >= count) {
            wcscat_s(text, count, L" ...");
            return;
        }
        wcscat_s(text, count, size);
        used += size_t(length);
    }
}

// fromsoftres.3: the engine's size lists from the window object (FindSizeLists), where they were last found first (the
// engine builds them again at the same place). Logged when what is found (the active mode's list included) changes.
// Under gMutex.
void RefreshListsLocked() noexcept
{
    const ULONGLONG now = GetTickCount64();
    const int32_t modeNow = gMode.load();
    if (gListsMs && now - gListsMs < (gLists.found ? kListsMs : kListsRetryMs) && modeNow == gListsMode) return;
    gListsMs = now;
    gListsMode = modeNow;
    LARGE_INTEGER start{}, end{}, frequency{};
    QueryPerformanceCounter(&start);
    const auto read = [](uint64_t address, void* to, size_t bytes) { return ReadGuarded(address, to, bytes); };
    uint8_t bytes[kObjectBytes]{};
    const size_t size = gObject ? ReadObject(gObject, bytes) : 0;
    fp::SizeLists lists;
    lists.why = size ? "no_lists" : "no_object";
    if (size && gLists.found && gLists.at + 3 * sizeof(uint64_t) <= size) {
        bool all = true;
        for (size_t mode = 0; mode < 3 && all; ++mode) {
            uint64_t pointer = 0;
            std::memcpy(&pointer, bytes + gLists.at + mode * sizeof(uint64_t), sizeof(pointer));
            all = fp::ReadSizeList(pointer, read, lists.lists[mode]);
        }
        if (all) {
            lists.found = true;
            lists.at = gLists.at;
            lists.rows = 1;
            lists.why = "found";
        }
    }
    if (!lists.found && size) lists = fp::FindSizeLists(bytes, size, read);
    gLists = lists;
    // fromsoftres.4: the read is on the presenting thread; one that takes a while is said (a few times).
    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&frequency);
    const double took = frequency.QuadPart ? double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart) : 0.0;
    if (took > 2.0 && gListsSlowLogs < 4) {
        ++gListsSlowLogs;
        Log(L"reading the engine's size lists took %.1f ms (%hs, %u rows)", took, lists.why, lists.rows);
    }
    // What was found, as one number: the lists' place and sizes and the active mode (FNV-1a).
    const int32_t mode = gMode.load();
    uint64_t key = 14695981039346656037ull;
    const auto mix = [&key](uint64_t value) { key = (key ^ value) * 1099511628211ull; };
    mix(lists.found);
    mix(lists.at);
    mix(uint64_t(uint32_t(mode)));
    mix(lists.rows);
    for (const fp::SizeList& list : lists.lists) {
        mix(list.entries);
        for (uint32_t index = 0; index < 2 * list.count; ++index) mix(list.sizes[index]);
    }
    if (key == gListsLogged || gListsLogs >= 8) return;
    gListsLogged = key;
    ++gListsLogs;
    if (!lists.found) {
        Log(L"the engine's size lists were not found (%hs, %u rows of three): the DLSS mode's own size is asked, which the engine takes only if its list for the mode holds it",
            lists.why, lists.rows);
        return;
    }
    wchar_t sizes[440]{};
    if (mode >= 0 && mode <= 2) SizesText(lists.lists[mode], sizes, std::size(sizes));
    Log(L"the engine's size lists at +0x%llX: window %u sizes (%u entries), full screen %u (%u), borderless %u (%u); %hs takes %ls",
        static_cast<unsigned long long>(lists.at), lists.lists[0].count, lists.lists[0].entries, lists.lists[1].count,
        lists.lists[1].entries, lists.lists[2].count, lists.lists[2].entries, fp::ScreenModeName(mode), sizes);
}

// fromsoftres.5: the player's own resolution back in both structs (fromsoft_policy.h PlanPutBack), the current one first:
// an update between the two stores then applies the size the game has already. Under gMutex.
void PutBackLocked(const fp::ScreenBlock& current, const fp::ScreenBlock& wanted, bool reached) noexcept
{
    if (gPlayer.mode != gPending.mode) return;
    const fp::PutBack plan = fp::PlanPutBack(gFound, current, wanted, gPending.mode, gPending.width, gPending.height,
        gPlayer.width, gPlayer.height);
    if (!plan.write) return;
    const bool written = WritePairGuarded(gObject + plan.currentAt, gPlayer.width, gPlayer.height)
        && WritePairGuarded(gObject + plan.wantedAt, gPlayer.width, gPlayer.height);
    if (!written) { gObject = 0; return; }
    gOurs = false;
    HoldLocked(reached);
    static std::atomic<uint32_t> logged{0};
    if (logged.fetch_add(1) < 12)
        Log(L"the player's own %hs resolution %dx%d is back in the engine's settings, so that it saves that one; %hs",
            fp::ScreenModeName(gPending.mode), gPlayer.width, gPlayer.height,
            reached ? "the game goes on rendering at the size asked" : "the game did not follow the ask");
}

// fromsoftres.3: the last ask read back from the engine's two structs, kReadBackMs after it: taken, put back, replaced,
// still waiting or the mode changed (fromsoft_policy.h JudgeAsk), with what the game renders then. Under gMutex.
void WatchAskLocked(uint32_t gameWidth, uint32_t gameHeight) noexcept
{
    if (!gPending.on) return;
    if (!gObject || gPending.mode < 0 || gPending.mode > 2) { gPending.on = false; return; }
    const ULONGLONG since = GetTickCount64() - gPending.at;
    if (since < kReadBackMs[gPending.step]) return;
    uint8_t bytes[kObjectBytes]{};
    const size_t size = ReadObject(gObject, bytes);
    fp::ScreenBlock current, wanted;
    const bool haveCurrent = size && fp::ReadBlock(bytes, size, gFound.current, current);
    const bool haveWanted = size && gFound.wanted != SIZE_MAX && fp::ReadBlock(bytes, size, gFound.wanted, wanted);
    if (!haveCurrent) {
        Log(L"after %llu ms the window object could not be read for the ask for %dx%d", static_cast<unsigned long long>(since),
            gPending.width, gPending.height);
        gPending.on = false;
        return;
    }
    const int32_t mode = gPending.mode;
    const fp::AskOutcome outcome = fp::JudgeAsk(current, haveWanted ? &wanted : nullptr, mode, gPending.width, gPending.height,
        gPending.oldWidth, gPending.oldHeight);
    Log(L"after %llu ms the ask for %dx%d in %hs is %hs: wanted struct %hs %dx%d, current struct %hs %dx%d; the game renders %ux%u",
        static_cast<unsigned long long>(since), gPending.width, gPending.height, fp::ScreenModeName(mode), fp::AskOutcomeName(outcome),
        haveWanted ? fp::ScreenModeName(wanted.mode) : "-", haveWanted ? wanted.width[mode] : 0, haveWanted ? wanted.height[mode] : 0,
        fp::ScreenModeName(current.mode), current.width[mode], current.height[mode], gameWidth, gameHeight);
    // fromsoftres.5: applied, and the game renders at it (or did not follow within the last look): the player's own again.
    const bool reached = gameWidth == uint32_t(gPending.width) && gameHeight == uint32_t(gPending.height);
    if (outcome == fp::AskOutcome::eTaken && gOurs && haveWanted
        && ((reached && since >= kPutBackMs) || gPending.step + 1 >= std::size(kReadBackMs))) {
        PutBackLocked(current, wanted, reached);
        gPending.on = false;
        return;
    }
    ++gPending.step;
    if (gPending.step >= std::size(kReadBackMs) || outcome == fp::AskOutcome::ePutBack || outcome == fp::AskOutcome::eReplaced
        || outcome == fp::AskOutcome::eModeChanged)
        gPending.on = false;
}

// The object and its screen settings, checked against the game's size now (or the size last asked). Under gMutex.
bool LocateLocked(uint32_t gameWidth, uint32_t gameHeight, const char*& why) noexcept
{
    uint8_t bytes[kObjectBytes]{};
    if (gObject) {
        // The current struct where it was found, still a screen settings struct for the game's size or the size asked
        // (once the engine applied an ask it holds the ask a frame or two before the game renders at it).
        const size_t size = ReadObject(gObject, bytes);
        fp::ScreenBlock block;
        // fromsoftres.5: or the player's own, put back while the game renders at the size asked.
        if (size && fp::ReadBlock(bytes, size, gFound.current, block)
            && (fp::ScreenStruct(block, gameWidth, gameHeight, gAskedWidth, gAskedHeight)
                || (gPlayer.held && block.mode == gPlayer.mode
                    && fp::ScreenStruct(block, uint32_t(gPlayer.width), uint32_t(gPlayer.height))))) {
            gFound.block = block;
            gMode = block.mode;
            return true;
        }
        static std::atomic<uint32_t> lost{0};
        if (lost.fetch_add(1) < 8)
            Log(L"the screen settings at +0x%llX no longer read as the game's %ux%u (mode %d, %dx%d); looking again",
                static_cast<unsigned long long>(gFound.current), gameWidth, gameHeight, block.mode,
                block.mode >= 0 && block.mode <= 2 ? block.width[block.mode] : 0,
                block.mode >= 0 && block.mode <= 2 ? block.height[block.mode] : 0);
        gObject = 0;
    }
    const ULONGLONG now = GetTickCount64();
    if (gLookedMs && now - gLookedMs < kLookMs) { why = gWhy.load(); return false; }
    gLookedMs = now;
    Image image;
    if (!ReadImage(image)) { Fail("image", why); return false; }
    // fromsoftres.2: the window object the last scan found, while it still starts with the class's vtable; the
    // executable's data (14 MB in Elden Ring) is scanned again only when it does not.
    if (gWindow) {
        uint64_t first = 0;
        uintptr_t begin = 0, end = 0;
        if (!ReadableRegion(gWindow, begin, end) || gWindow + sizeof(first) > end
            || !CopyGuarded(&first, reinterpret_cast<const void*>(gWindow), sizeof(first)) || first != gVtable.load()) {
            Log(L"CS::CSWindowImp at 0x%llX is gone; looking again", static_cast<unsigned long long>(gWindow));
            gWindow = 0;
        }
    }
    if (!gWindow) {
        ObjectScan scan;
        scan.vtable = gVtable.load();
        if (!ScanObjectsGuarded(image, scan)) { Fail("object_scan_fault", why); return false; }
        if (scan.count != 1) {
            static std::atomic<uint32_t> logged{0};
            if (logged.fetch_add(1) < 4) Log(L"CS::CSWindowImp objects found: %u (of %llu pointers looked at); one is needed", scan.count,
                static_cast<unsigned long long>(scan.pointers));
            Fail(scan.count ? "objects_many" : "object_not_found", why);
            return false;
        }
        gWindow = scan.found[0];
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1) < 4) Log(L"CS::CSWindowImp object at 0x%llX (of %llu pointers looked at)",
            static_cast<unsigned long long>(gWindow), static_cast<unsigned long long>(scan.pointers));
    }
    const size_t size = ReadObject(gWindow, bytes);
    const fp::Found found = !size ? fp::Found{}
        : gPlayer.held ? fp::FindScreenBlock(bytes, size, gameWidth, gameHeight, uint32_t(gPlayer.width), uint32_t(gPlayer.height))
        : fp::FindScreenBlock(bytes, size, gameWidth, gameHeight, gAskedWidth, gAskedHeight);
    if (!found.found) {
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1) < 4) Log(L"CS::CSWindowImp at 0x%llX: no screen settings for the game's %ux%u (%hs, %u structs, %u of the shape)",
            static_cast<unsigned long long>(gWindow), gameWidth, gameHeight, found.why, found.candidates, found.shapes);
        Fail(found.why && *found.why ? found.why : "no_screen_struct", why);
        return false;
    }
    gObject = gWindow;
    gFound = found;
    gMode = found.block.mode;
    if (!gLoggedFound) {
        gLoggedFound = true;
        Log(L"CS::CSWindowImp at 0x%llX (vtable RVA 0x%llX): screen settings current at +0x%llX, wanted (asks written here) at +0x%llX (%hs), mode %hs; window %dx%d, full screen %dx%d, borderless %dx%d",
            static_cast<unsigned long long>(gObject), static_cast<unsigned long long>(gVtable.load() - uintptr_t(image.base)),
            static_cast<unsigned long long>(found.current),
            static_cast<unsigned long long>(found.wanted != SIZE_MAX ? found.wanted : found.current),
            found.why, fp::ScreenModeName(found.block.mode), found.block.width[0], found.block.height[0], found.block.width[1],
            found.block.height[1], found.block.width[2], found.block.height[2]);
    }
    return true;
}

// Under gMutex. `own`: the player's resolution again (GiveBack), which the engine had before and is not looked up.
bool AskLocked(uint32_t gameWidth, uint32_t gameHeight, uint32_t width, uint32_t height, bool own, const char*& why) noexcept
{
    if (!LocateLocked(gameWidth, gameHeight, why)) return false;
    const fp::Write planned = fp::PlanWrite(gFound, width, height);
    if (!planned.write) { Fail(planned.why, why); return false; }
    const int32_t mode = gFound.block.mode;
    int32_t oldWidth = gFound.block.width[mode], oldHeight = gFound.block.height[mode];
    // fromsoftres.4: a size the engine's list for the mode does not hold is not asked for. The engine would write the
    // desktop's size over it, after rebuilding its lists from the display's modes (0.4 s without a frame, 23:23:41).
    if (!own && gLists.found && !fp::Listed(gLists.lists[mode], width, height)) {
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1) < 4)
            Log(L"not asked for %ux%u in %hs: the engine's list for the mode does not hold it", width, height, fp::ScreenModeName(mode));
        Fail("not_listed", why);
        return false;
    }
    // fromsoftres.4: the pair as one 8-byte store where it is aligned (the engine reads it as one); else the height
    // first, as before.
    const uintptr_t pairAt = gObject + planned.widthAt;
    const bool whole = !(pairAt & 0x7) && planned.heightAt == planned.widthAt + 4;
    bool written = whole ? WritePairGuarded(pairAt, int32_t(width), int32_t(height))
        : WriteGuarded(gObject + planned.heightAt, int32_t(height)) && WriteGuarded(pairAt, int32_t(width));
    const bool differ = fp::NeedsDifference(gFound, width, height, gameWidth, gameHeight);
    if (written && differ) {
        written = WritePairGuarded(gObject + gFound.current + size_t(mode) * 8, int32_t(gameWidth), int32_t(gameHeight));
        oldWidth = int32_t(gameWidth);
        oldHeight = int32_t(gameHeight);
    }
    if (!written) {
        gObject = 0;
        Fail("write_fault", why);
        return false;
    }
    // fromsoftres.5: what the structs held is the player's own, unless an ask of ours is still in them.
    if (!gOurs || gPlayer.mode != mode) {
        gPlayer.mode = mode;
        gPlayer.width = gFound.block.width[mode];
        gPlayer.height = gFound.block.height[mode];
    }
    gOurs = int32_t(width) != gPlayer.width || int32_t(height) != gPlayer.height;
    HoldLocked(false);
    gAskedWidth = width;
    gAskedHeight = height;
    gWhy = "asked";
    Log(L"asked the engine for %ux%u in %hs (its %hs resolution was %dx%d; the game renders %ux%u; written at +0x%llX%hs%hs; %hs)",
        width, height, fp::ScreenModeName(mode), fp::ScreenModeName(mode), oldWidth, oldHeight, gameWidth, gameHeight,
        static_cast<unsigned long long>(planned.widthAt), whole ? " as one store" : " in two stores",
        differ ? ", the current struct set to the game's size" : "",
        own ? "the player's own" : gLists.found ? "in the engine's list for the mode" : "the engine's lists not known");
    gPending = PendingAsk{true, GetTickCount64(), mode, int32_t(width), int32_t(height), oldWidth, oldHeight, 0};
    return true;
}
} // namespace

bool Detect() noexcept
{
    std::call_once(gDetectOnce, [] {
        Image image;
        fp::ClassVtable found;
        const bool read = ReadImage(image) && FindVtableGuarded(image, found);
        gVtable = found.vtable;
        if (found.vtable)
            Log(L"FromSoftware CS engine: CS::CSWindowImp's vtable at RVA 0x%llX; the DLSS mode's resolution is asked of the engine in full screen and borderless",
                static_cast<unsigned long long>(found.vtable - uintptr_t(image.base)));
        else if (!read)
            Log(L"the executable's image could not be read for CS::CSWindowImp (%hs)", found.why);
        else if (found.names)   // the name without its vtable (another engine's name has none: nothing is logged)
            Log(L"CS::CSWindowImp's name is in the executable but its vtable was not found (%hs: %u names, %u locators, %u vtables); the engine is not asked",
                found.why, found.names, found.locators, found.vtables);
    });
    return gVtable.load() != 0;
}

bool Askable(uint32_t gameWidth, uint32_t gameHeight, const char*& why) noexcept
{
    why = "";
    if (!Detect()) { why = "not_fromsoft"; return false; }
    try {
        std::lock_guard lock(gMutex);
        // fromsoftres.3: the last ask read back (before the struct is checked again: an engine that put back a size of
        // its own may no longer be at the game's).
        WatchAskLocked(gameWidth, gameHeight);
        // fromsoftres.5: the engine went back to the player's resolution, which its settings hold.
        if (gPlayer.held && gameWidth == uint32_t(gPlayer.width) && gameHeight == uint32_t(gPlayer.height)) {
            gReturned = GetTickCount64() - gPlayer.heldAt >= kReturnedMs;
            HoldLocked(false);
        }
        if (!LocateLocked(gameWidth, gameHeight, why)) return false;
        if (gFound.block.mode == int32_t(fp::ScreenMode::eWindow)) { Fail("windowed", why); return false; }
        RefreshListsLocked();
        gWhy = "";
        return true;
    } catch (...) {
        why = "exception";
        return false;
    }
}

bool Ask(uint32_t gameWidth, uint32_t gameHeight, uint32_t width, uint32_t height, const char*& why) noexcept
{
    why = "";
    if (!Detect()) { why = "not_fromsoft"; return false; }
    try {
        std::lock_guard lock(gMutex);
        return AskLocked(gameWidth, gameHeight, width, height, false, why);
    } catch (...) {
        why = "exception";
        return false;
    }
}

bool TakeReturned() noexcept
{
    try {
        std::lock_guard lock(gMutex);
        const bool returned = gReturned;
        gReturned = false;
        return returned;
    } catch (...) {
        return false;
    }
}

void GiveBack(uint32_t gameWidth, uint32_t gameHeight) noexcept
{
    if (!gHeld.load()) return;
    try {
        std::lock_guard lock(gMutex);
        if (!gPlayer.held) return;
        if (gameWidth == uint32_t(gPlayer.width) && gameHeight == uint32_t(gPlayer.height)) { HoldLocked(false); return; }
        const char* why = "";
        if (AskLocked(gameWidth, gameHeight, uint32_t(gPlayer.width), uint32_t(gPlayer.height), true, why)) gPending.on = false;
    } catch (...) {}
}

uint32_t ListedSizes(uint32_t* pairs, uint32_t capacity) noexcept
{
    if (!pairs || !capacity) return 0;
    try {
        std::lock_guard lock(gMutex);
        const int32_t mode = gMode.load();
        if (!gObject || !gLists.found || mode < 0 || mode > 2) return 0;
        const fp::SizeList& list = gLists.lists[mode];
        const uint32_t count = list.count < capacity ? list.count : capacity;
        std::memcpy(pairs, list.sizes, size_t(count) * 2 * sizeof(uint32_t));
        return count;
    } catch (...) {
        return 0;
    }
}

const char* LastWhy() noexcept { return gWhy.load(); }
const char* ModeName() noexcept { return fp::ScreenModeName(gMode.load()); }
}
