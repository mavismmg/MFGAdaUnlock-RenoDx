#pragma once
// SceneFeed (V1.8, fromsoftres.1): the decisions of FromSoftware's engine route (fromsoft_screen.h) that need no game,
// so tests/scene_feed/live_policy_tests.cpp checks them on the CPU.
//
// FromSoftware's CS engine (Elden Ring; the generation whose window object is CS::CSWindowImp, an FD4 singleton) keeps
// the player's screen settings as one struct, twice in that object: the settings wanted (the later struct) and its copy
// of what it applied last (the earlier, "current"). Each struct starts with the window, full-screen and borderless
// resolutions (three width, height pairs of int32) and the screen mode (int32: 0 window, 1 full screen, 2 borderless).
// Every update the engine compares the two (eldenring.exe 2.7.2.0: 0x140E93D80 calling 0x140E96990), and where they
// differ checks the wanted struct against its size lists (0x140E95E30), copies it over the current one (0x140E95C00,
// destination first) and resizes to the current one's pair for the screen mode (0x140E92750 reads +0x6C after that
// copy), the swap chain and window included, live, as after its own options menu. Elden Ring 2.x: current at +0x6C,
// wanted at +0xD0, 0x64 bytes each. fromsoftres.4: an ask is written into the wanted struct. fromsoftres.1-3 wrote the
// current one, which the engine took for a stale copy and put the wanted one back over (6 Dec 2026, 23:23: 1280x720 and
// 2560x1440 asked in full screen, both listed, both "put back" within 0.4 s). Nothing here assumes those offsets: the
// structs are found by their values (FindScreenBlock).
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace scene_feed::fromsoft_policy
{
enum class ScreenMode : int32_t { eWindow = 0, eFullScreen = 1, eBorderless = 2 };

struct ScreenBlock
{
    int32_t width[3]{}, height[3]{};   // per ScreenMode
    int32_t mode = -1;
};
inline constexpr size_t kBlockBytes = 7 * sizeof(int32_t);
// The farthest the wanted struct lies after the current one (Elden Ring: 0x64).
inline constexpr size_t kMaxBlockGap = 0x100;

constexpr bool PlausibleSize(int32_t width, int32_t height) noexcept
{
    return width >= 320 && width <= 16384 && height >= 200 && height <= 16384;
}

inline bool ReadBlock(const uint8_t* bytes, size_t size, size_t at, ScreenBlock& out) noexcept
{
    if (!bytes || at + kBlockBytes > size) return false;
    int32_t values[7]{};
    std::memcpy(values, bytes + at, sizeof(values));
    for (int i = 0; i < 3; ++i) {
        out.width[i] = values[2 * i];
        out.height[i] = values[2 * i + 1];
    }
    out.mode = values[6];
    return true;
}

inline bool SameBlock(const ScreenBlock& a, const ScreenBlock& b) noexcept
{
    for (int i = 0; i < 3; ++i)
        if (a.width[i] != b.width[i] || a.height[i] != b.height[i]) return false;
    return a.mode == b.mode;
}

// The shape of a screen settings struct: a known mode and three plausible resolutions.
inline bool ScreenShape(const ScreenBlock& block) noexcept
{
    if (block.mode < 0 || block.mode > 2) return false;
    for (int i = 0; i < 3; ++i)
        if (!PlausibleSize(block.width[i], block.height[i])) return false;
    return true;
}

// A screen settings struct of this game: its shape, and the active mode's resolution the size the game renders at now
// (`gameWidth` x `gameHeight`), or the size last asked for (`askedWidth` x `askedHeight`, 0 for none: the engine applies
// an ask at its next update, so for a frame or two the game is still at its old size).
inline bool ScreenStruct(const ScreenBlock& block, uint32_t gameWidth, uint32_t gameHeight, uint32_t askedWidth = 0,
    uint32_t askedHeight = 0) noexcept
{
    if (!ScreenShape(block)) return false;
    const uint32_t width = uint32_t(block.width[block.mode]), height = uint32_t(block.height[block.mode]);
    return (width == gameWidth && height == gameHeight) || (askedWidth && width == askedWidth && height == askedHeight);
}

struct Found
{
    bool found = false;
    size_t current = 0;            // the engine's copy of what it applied last (the struct checked against the game)
    size_t wanted = SIZE_MAX;      // the settings it applies, the struct an ask writes; SIZE_MAX when not told apart
    ScreenBlock block;             // the current struct's values
    uint32_t candidates = 0;       // structs that passed ScreenStruct
    uint32_t shapes = 0;           // structs that passed ScreenShape (candidates included)
    const char* why = "";
};

// In the first `size` bytes of the window object, at 4-byte steps: the structs that pass ScreenStruct. Two with the same
// values, the later within kMaxBlockGap: the earlier is the current one (the engine copies the wanted one over it when
// it applies), the later the wanted one. One, with no other struct of the shape: it, both. Anything else: none (fail
// closed); notably one of this game's size beside another of the shape, which is the moment an ask waits for the engine
// (current and wanted differ), when the one that matches could be either.
inline Found FindScreenBlock(const uint8_t* bytes, size_t size, uint32_t gameWidth, uint32_t gameHeight,
    uint32_t askedWidth = 0, uint32_t askedHeight = 0) noexcept
{
    Found out;
    size_t at[3]{};
    ScreenBlock blocks[3];
    for (size_t offset = 0; offset + kBlockBytes <= size; offset += 4) {
        ScreenBlock block;
        if (!ReadBlock(bytes, size, offset, block) || !ScreenShape(block)) continue;
        ++out.shapes;
        if (!ScreenStruct(block, gameWidth, gameHeight, askedWidth, askedHeight)) continue;
        if (out.candidates < 3) {
            at[out.candidates] = offset;
            blocks[out.candidates] = block;
        }
        ++out.candidates;
    }
    if (out.candidates == 2 && at[1] - at[0] >= kBlockBytes && at[1] - at[0] <= kMaxBlockGap && SameBlock(blocks[0], blocks[1])) {
        out.found = true;
        out.current = at[0];
        out.wanted = at[1];
        out.block = blocks[0];
        out.why = "current_and_wanted";
        return out;
    }
    if (out.candidates == 1 && out.shapes == 1) {
        out.found = true;
        out.current = at[0];
        out.block = blocks[0];
        out.why = "one_struct";
        return out;
    }
    out.why = out.candidates == 0 ? "no_screen_struct" : out.candidates == 1 ? "settings_changing"
        : out.candidates == 2 ? "two_structs_unlike" : "too_many_structs";
    return out;
}

// Where an ask for `width` x `height` goes: the active mode's pair in the wanted struct (the only one, where no twin was
// told apart). Full screen and borderless only: in a window the resolution is the window's size, which would shrink with
// it. The pair is 8 bytes, written as one store where it is 8-byte aligned (fromsoft_screen.cpp), so the engine never
// reads a new width with an old height, a size its list does not hold.
struct Write
{
    bool write = false;
    size_t widthAt = 0, heightAt = 0;
    const char* why = "";
};
inline Write PlanWrite(const Found& found, uint32_t width, uint32_t height) noexcept
{
    Write out;
    if (!found.found) { out.why = found.why && *found.why ? found.why : "not_found"; return out; }
    if (found.block.mode == int32_t(ScreenMode::eWindow)) { out.why = "windowed"; return out; }
    if (!PlausibleSize(int32_t(width), int32_t(height))) { out.why = "size"; return out; }
    out.write = true;
    out.widthAt = (found.wanted != SIZE_MAX ? found.wanted : found.current) + size_t(found.block.mode) * 8;
    out.heightAt = out.widthAt + 4;
    out.why = "write";
    return out;
}

// fromsoftres.5: the engine compares its two structs and does nothing while they are equal. An ask for the pair they
// hold, while the game renders at another size (the player's pair was put back under a smaller picture, or the buffers
// did not follow an earlier ask), needs a difference first: the current struct gets the game's size.
inline bool NeedsDifference(const Found& found, uint32_t width, uint32_t height, uint32_t gameWidth, uint32_t gameHeight) noexcept
{
    if (!found.found || found.wanted == SIZE_MAX || found.block.mode < 0 || found.block.mode > 2) return false;
    return found.block.width[found.block.mode] == int32_t(width) && found.block.height[found.block.mode] == int32_t(height)
        && PlausibleSize(int32_t(gameWidth), int32_t(gameHeight)) && (gameWidth != width || gameHeight != height);
}

// fromsoftres.5: the player's own resolution for the screen mode, put back into both structs after an ask was applied.
// The engine saves its current struct when the player leaves its options menu (eldenring.exe 2.7.2.0: 0x140E94540), so an
// ask left there became the player's setting (Elden Ring, 22 Dec 2026: 2560x1440 in GraphicsConfig.xml). Equal structs
// change nothing in the engine, which goes on rendering at the size asked. Only where both hold exactly that ask.
struct PutBack
{
    bool write = false;
    size_t currentAt = 0, wantedAt = 0;   // the mode's pair in each struct
};
inline PutBack PlanPutBack(const Found& found, const ScreenBlock& current, const ScreenBlock& wanted, int32_t mode,
    int32_t askedWidth, int32_t askedHeight, int32_t playerWidth, int32_t playerHeight) noexcept
{
    PutBack out;
    if (!found.found || found.wanted == SIZE_MAX || mode < 1 || mode > 2 || !PlausibleSize(playerWidth, playerHeight)) return out;
    if (current.mode != mode || !SameBlock(current, wanted)) return out;
    if (current.width[mode] != askedWidth || current.height[mode] != askedHeight) return out;
    if (askedWidth == playerWidth && askedHeight == playerHeight) return out;
    out.write = true;
    out.currentAt = found.current + size_t(mode) * 8;
    out.wantedAt = found.wanted + size_t(mode) * 8;
    return out;
}

inline const char* ScreenModeName(int32_t mode) noexcept
{
    return mode == 0 ? "window" : mode == 1 ? "full_screen" : mode == 2 ? "borderless" : "unknown";
}

// fromsoftres.3: the sizes the engine takes for each screen mode. Its window object keeps one list per mode, in the
// modes' order (window, full screen, borderless; Elden Ring 2.7.2.0: pointers at +0x140, +0x148, +0x150), each a
// pointer to a 0x30-byte object built again at every change of the settings (eldenring.exe 0x140E95000, 0x140E9A2D0):
// a vector of 16-byte entries, its first at +8, the end at +0x10 and its capacity's end at +0x18; each entry a width, a
// height, then the refresh rate's numerator and denominator. The engine's check of the settings asked for (0x140E95E30
// with 0x140E9AF10) looks a pair up in its mode's list by width and height alone and writes the desktop's size
// (GetSystemMetrics) over one it does not find, without a word: an ask for a size not listed changes nothing (Elden
// Ring, 6 Dec 2026: 2560x1440 and 1280x720 asked in full screen, no resize). The lists are found by their shape, as the
// screen settings are by their values: three list pointers in a row, each to a vector of plausible sizes. No such row,
// or more than one: none (fail closed).
inline constexpr size_t kListObjectBytes = 0x30;
inline constexpr size_t kListEntryBytes = 16;
inline constexpr uint32_t kMaxListEntries = 512;   // entries a list may have (a display lists a few hundred modes at most)
inline constexpr uint32_t kMaxListSizes = 64;      // distinct sizes kept per list

struct SizeList
{
    uint32_t entries = 0;                  // entries in the engine's list (a size once per refresh rate)
    uint32_t count = 0;                    // distinct sizes kept, in the list's order
    uint32_t sizes[2 * kMaxListSizes]{};   // width, height in turn
};

struct SizeLists
{
    bool found = false;
    size_t at = 0;            // the window list's pointer, from the window object's start
    SizeList lists[3];        // per ScreenMode
    uint32_t rows = 0;        // rows of three list pointers found
    const char* why = "";     // "found", "no_lists", "lists_many"
};

// One list from the pointer to its object. `read(address, to, bytes)` copies the game's memory, false where it cannot.
template <class Read>
inline bool ReadSizeList(uint64_t object, Read& read, SizeList& out) noexcept
{
    out = SizeList{};
    if (!object || (object & 0x7)) return false;
    uint8_t header[kListObjectBytes]{};
    if (!read(object, header, sizeof(header))) return false;
    uint64_t begin = 0, end = 0, capacity = 0;
    std::memcpy(&begin, header + 0x8, sizeof(begin));
    std::memcpy(&end, header + 0x10, sizeof(end));
    std::memcpy(&capacity, header + 0x18, sizeof(capacity));
    if (!begin || (begin & 0x3) || end <= begin || capacity < end) return false;
    const uint64_t bytes = end - begin;
    if (bytes % kListEntryBytes || (capacity - begin) % kListEntryBytes || bytes / kListEntryBytes > kMaxListEntries) return false;
    uint8_t entries[kMaxListEntries * kListEntryBytes];
    if (!read(begin, entries, size_t(bytes))) return false;
    out.entries = uint32_t(bytes / kListEntryBytes);
    for (uint32_t index = 0; index < out.entries; ++index) {
        int32_t size[2]{};
        std::memcpy(size, entries + size_t(index) * kListEntryBytes, sizeof(size));
        if (!PlausibleSize(size[0], size[1])) { out = SizeList{}; return false; }
        bool seen = false;
        for (uint32_t kept = 0; kept < out.count && !seen; ++kept)
            seen = out.sizes[2 * kept] == uint32_t(size[0]) && out.sizes[2 * kept + 1] == uint32_t(size[1]);
        if (seen || out.count >= kMaxListSizes) continue;
        out.sizes[2 * out.count] = uint32_t(size[0]);
        out.sizes[2 * out.count + 1] = uint32_t(size[1]);
        ++out.count;
    }
    return true;
}

// The three lists from the window object's first `size` bytes (8-byte places).
template <class Read>
inline SizeLists FindSizeLists(const uint8_t* object, size_t size, Read& read) noexcept
{
    SizeLists out;
    out.why = "no_lists";
    if (!object) return out;
    for (size_t at = 0; at + 3 * sizeof(uint64_t) <= size; at += sizeof(uint64_t)) {
        SizeList lists[3];
        bool all = true;
        for (size_t mode = 0; mode < 3 && all; ++mode) {
            uint64_t pointer = 0;
            std::memcpy(&pointer, object + at + mode * sizeof(uint64_t), sizeof(pointer));
            all = ReadSizeList(pointer, read, lists[mode]);
        }
        if (!all) continue;
        if (++out.rows == 1) {
            out.at = at;
            for (size_t mode = 0; mode < 3; ++mode) out.lists[mode] = lists[mode];
        }
    }
    if (out.rows == 1) {
        out.found = true;
        out.why = "found";
    } else if (out.rows > 1) {
        const uint32_t rows = out.rows;
        out = SizeLists{};
        out.rows = rows;
        out.why = "lists_many";
    }
    return out;
}

// The list for `mode` holds `width` x `height`.
inline bool Listed(const SizeList& list, uint32_t width, uint32_t height) noexcept
{
    for (uint32_t index = 0; index < list.count; ++index)
        if (list.sizes[2 * index] == width && list.sizes[2 * index + 1] == height) return true;
    return false;
}

// fromsoftres.3: what the engine made of an ask, from its two structs read after it: `current` and `wanted` (the struct
// written; null when no twin was told apart, `current` being the one written), the screen mode and the pair asked for,
// and the pair before.
enum class AskOutcome : uint32_t
{
    eWaiting,       // the wanted struct holds the ask, the current one not yet
    eTaken,         // both hold it: the engine checked it and applied it
    ePutBack,       // the struct written holds the size before again: the engine kept its own
    eReplaced,      // the struct written holds a size neither asked nor had before (the engine's default)
    eModeChanged,   // the screen mode is another now (the player changed it)
};
inline const char* AskOutcomeName(AskOutcome outcome) noexcept
{
    switch (outcome) {
    case AskOutcome::eWaiting: return "waiting";
    case AskOutcome::eTaken: return "taken";
    case AskOutcome::ePutBack: return "put_back";
    case AskOutcome::eReplaced: return "replaced";
    default: return "mode_changed";
    }
}
inline AskOutcome JudgeAsk(const ScreenBlock& current, const ScreenBlock* wanted, int32_t mode, int32_t width,
    int32_t height, int32_t oldWidth, int32_t oldHeight) noexcept
{
    if (mode < 0 || mode > 2 || current.mode != mode || (wanted && wanted->mode != mode)) return AskOutcome::eModeChanged;
    const ScreenBlock& written = wanted ? *wanted : current;
    if (written.width[mode] == width && written.height[mode] == height) {
        // No twin: the struct holds it, all there is to see.
        const bool copied = !wanted || (current.width[mode] == width && current.height[mode] == height);
        return copied ? AskOutcome::eTaken : AskOutcome::eWaiting;
    }
    if (written.width[mode] == oldWidth && written.height[mode] == oldHeight) return AskOutcome::ePutBack;
    return AskOutcome::eReplaced;
}

// fromsoftres.2: a class's vtable from its C++ RTTI in the game's executable as mapped. MSVC keeps a class's type
// descriptor (its decorated name 16 bytes in) in writable data, .data, where type_info caches its undecorated name; the
// complete object locator that names the descriptor, and the vtable that follows a pointer to that locator, are in
// read-only data, .rdata. fromsoftres.1 looked for the name in read-only data only and so never found the engine:
// Elden Ring 2.7.2.0 keeps all 11,260 of its class names in .data (CS::CSWindowImp's at RVA 0x3D12560, its locator at
// 0x3375750, its vtable at 0x2C03498), and the route never ran ("dlss doesnt work on elden ring", 6 Dec 2026: the menu's
// modes stayed DLAA). The name is looked for in every data part (code is not), and every place it is found is followed.
struct ImagePart
{
    const uint8_t* begin = nullptr;
    size_t size = 0;
    bool readOnly = false;   // read, not written, not executed (.rdata): locators, vtables
    bool writable = false;   // written, not executed (.data): type descriptors
};

struct ClassVtable
{
    uintptr_t vtable = 0;    // the address of the vtable's first entry in the image, 0 for none
    uint32_t names = 0;      // places in data where the name was found
    uint32_t locators = 0;   // complete object locators of the class itself (offset 0) that name one of them
    uint32_t vtables = 0;    // vtables after a pointer to one of those locators
    const char* why = "";    // "found", or the step that found nothing: "no_name", "no_locator", "no_vtable",
                             // "several_vtables" (fail closed)
};

namespace detail
{
inline const uint8_t* FindText(const uint8_t* begin, size_t size, const char* text, size_t bytes) noexcept
{
    if (!begin || !bytes || size < bytes) return nullptr;
    const uint8_t* const end = begin + size;
    for (const uint8_t* at = begin; at + bytes <= end; ++at) {
        const void* hit = std::memchr(at, static_cast<unsigned char>(text[0]), size_t(end - at) - bytes + 1);
        if (!hit) return nullptr;
        at = static_cast<const uint8_t*>(hit);
        if (!std::memcmp(at, text, bytes)) return at;
    }
    return nullptr;
}

inline uint32_t Read32(const uint8_t* at) noexcept
{
    uint32_t value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
}
}

// `name`: the decorated name with its terminating zero (`bytes` includes it), as in the descriptor. `base`: the image's
// first byte; every RVA is from it, and a vtable's locator pointer holds the locator's address in the image.
inline ClassVtable FindClassVtable(const uint8_t* base, const ImagePart* parts, size_t count, const char* name,
    size_t bytes) noexcept
{
    ClassVtable out;
    out.why = "no_name";
    if (!base || !parts || !name || !bytes) return out;
    for (size_t data = 0; data < count; ++data) {
        const ImagePart& home = parts[data];
        if (!home.readOnly && !home.writable) continue;
        for (const uint8_t* at = detail::FindText(home.begin, home.size, name, bytes); at;
             at = detail::FindText(at + 1, size_t(home.begin + home.size - (at + 1)), name, bytes)) {
            ++out.names;
            // The type descriptor: its vtable pointer, a spare pointer, then the name.
            if (size_t(at - base) < 16 || size_t(at - base) - 16 > UINT32_MAX) continue;
            const uint32_t descriptor = uint32_t(at - 16 - base);
            // Its complete object locators (x64): signature 1, offset, cdOffset, the descriptor's RVA, the hierarchy's
            // RVA, the locator's own RVA. Offset 0: the vtable an object of the class starts with.
            for (size_t index = 0; index < count; ++index) {
                const ImagePart& part = parts[index];
                if (!part.readOnly || part.size < 24) continue;
                for (size_t place = 0; place + 24 <= part.size; place += 4) {
                    const uint8_t* locator = part.begin + place;
                    if (detail::Read32(locator + 12) != descriptor || detail::Read32(locator) != 1
                        || detail::Read32(locator + 4) != 0 || detail::Read32(locator + 20) != uint32_t(locator - base))
                        continue;
                    ++out.locators;
                    const uint64_t address = uint64_t(reinterpret_cast<uintptr_t>(locator));
                    for (size_t table = 0; table < count; ++table) {
                        const ImagePart& tables = parts[table];
                        if (!tables.readOnly) continue;
                        // 8-byte places of the image, the locator pointer followed by at least one entry.
                        const size_t skew = size_t(reinterpret_cast<uintptr_t>(tables.begin) & 7u);
                        for (size_t slot = skew ? 8 - skew : 0; slot + 16 <= tables.size; slot += 8) {
                            uint64_t value = 0;
                            std::memcpy(&value, tables.begin + slot, sizeof(value));
                            if (value != address) continue;
                            const uintptr_t vtable = reinterpret_cast<uintptr_t>(tables.begin + slot + 8);
                            if (vtable == out.vtable) continue;
                            ++out.vtables;
                            if (!out.vtable) out.vtable = vtable;
                        }
                    }
                }
            }
        }
    }
    if (out.vtables > 1) {
        out.vtable = 0;
        out.why = "several_vtables";
    } else {
        out.why = out.vtable ? "found" : !out.names ? "no_name" : !out.locators ? "no_locator" : "no_vtable";
    }
    return out;
}
}
