#pragma once

// dmfgmax.2: NVIDIA Dynamic MFG's limit, changed live in a loaded sl.dlss_g.
//
// The plug-in reads DRS key 0x10562D0F once (dynamic_max_policy.h) into its DLSS-G context and presentCommon reads
// that copy on every present: max = min(MultiFrameCountMax, set ? value : MultiFrameCountMax). The startup answer
// always sets it (dynamic_max_policy::Answer), so a later change is one aligned 32-bit store of the value.
//
// Where the copy lives is decoded from the plug-in's own code, never from its version, file or hash (traced in
// 2.14.0, 2.14.1/2.14.x production, 2.14.1 development, 2.14.16 OTA and the BF6/MSFS 2024 build):
//   readDRSKeys:   cmp byte [rcx+latch], 0 ...   mov edx, 0x10562D0F; mov rcx, rB; call readSingleDRSKey; ...
//                  mov qword [rB+value], rax     (value dword, then its set byte at +4)
//   its one caller: mov rCtx, [rip+slot] ... lea rcx, [rCtx+block]; call readDRSKeys
// Before a write the context must hold, at block: the keys-read byte set, the limit's set byte set and a value that
// one of our startup answers or our own last write put there. Anything else fails closed and the change waits for a
// restart, as before.
#include "provider_image.h"
#include "../third_party/minhook/src/hde/hde64.h"

#include <Windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <vector>

namespace dynamic_max_live
{
enum class Failure : uint32_t
{
    eNone = 0,
    eImage = 1,        // headers, sections or the exception table could not be read
    eNoKey = 2,        // no `mov edx, 0x10562D0F`: a plug-in without Dynamic MFG's limit (not a failure)
    eKeySite = 3,      // the key is loaded at more than one place
    eFunction = 4,     // the key's function is not in the exception table, or decoding it fails
    eKeyCall = 5,      // no `mov rcx, rB; call` after the key
    eKeyStore = 6,     // no qword store into [rB+disp] after the call
    eLatch = 7,        // no `cmp byte [rcx+disp8], 0` at the function's start
    eCaller = 8,       // not exactly one direct call to the function
    eCallerLea = 9,    // the call's argument is not `lea rcx, [rCtx+disp32]`
    eSlot = 10,        // rCtx is not loaded from exactly one global in the caller
    eSlotRegion = 11,  // that global is not in the image's writable, non-executable data
    eContext = 12,     // the context pointer or its key block is not committed read/write memory
    eNotRead = 13,     // the block's keys-read byte is not set yet
    eNotSet = 14,      // the limit's set byte is not set: our startup answer did not reach this plug-in
    eUnexpected = 15,  // the value is not one we answered or wrote
    eExchange = 16,    // the value changed during the exchange
    eReadback = 17,    // the value read back is not the one written
    eBusy = 18,        // Streamline's slShutdown holds the plug-ins (retried)
    eNoContext = 19,   // the plug-in has no context yet: loaded, not started (not a failure)
};

inline const char* FailureName(Failure failure) noexcept
{
    switch (failure)
    {
    case Failure::eNone: return "none";
    case Failure::eImage: return "image";
    case Failure::eNoKey: return "no_key";
    case Failure::eKeySite: return "key_site";
    case Failure::eFunction: return "function";
    case Failure::eKeyCall: return "key_call";
    case Failure::eKeyStore: return "key_store";
    case Failure::eLatch: return "latch";
    case Failure::eCaller: return "caller";
    case Failure::eCallerLea: return "caller_lea";
    case Failure::eSlot: return "slot";
    case Failure::eSlotRegion: return "slot_region";
    case Failure::eContext: return "context";
    case Failure::eNotRead: return "not_read";
    case Failure::eNotSet: return "not_set";
    case Failure::eUnexpected: return "unexpected";
    case Failure::eExchange: return "exchange";
    case Failure::eReadback: return "readback";
    case Failure::eBusy: return "busy";
    case Failure::eNoContext: return "no_context";
    }
    return "unknown";
}

// One image's copy of the limit: rva of the global holding the context pointer, the key block's offset in the
// context, and the value's and keys-read byte's offsets in that block.
struct Layout
{
    uint32_t slotRva = 0;
    uint32_t block = 0;
    uint32_t value = 0;
    uint32_t latch = 0;
    Failure failure = Failure::eImage;
    explicit operator bool() const noexcept { return failure == Failure::eNone; }
};

namespace detail
{
struct Section
{
    uint32_t rva = 0;
    uint32_t size = 0;
    uint32_t characteristics = 0;
};

struct Image
{
    uintptr_t base = 0;
    uint32_t size = 0;
    Section sections[40]{};
    uint32_t sectionCount = 0;
    std::vector<RUNTIME_FUNCTION> functions;
};

inline bool ReadImage(HMODULE module, Image& image)
{
    image.base = reinterpret_cast<uintptr_t>(module);
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (!provider_image::ImageSize(module, image.size) || !provider_image::SafeRead(image.base, dos)
        || !provider_image::SafeRead(image.base + static_cast<uintptr_t>(dos.e_lfanew), nt)) return false;
    const uintptr_t first = image.base + static_cast<uintptr_t>(dos.e_lfanew)
        + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    const uint32_t count = nt.FileHeader.NumberOfSections;
    if (count == 0 || count > std::size(image.sections)) return false;
    for (uint32_t i = 0; i < count; ++i)
    {
        IMAGE_SECTION_HEADER header{};
        if (!provider_image::SafeRead(first + i * sizeof(header), header)) return false;
        const uint32_t size = header.Misc.VirtualSize;
        if (header.VirtualAddress >= image.size || size > image.size - header.VirtualAddress) return false;
        image.sections[image.sectionCount++] = {header.VirtualAddress, size, header.Characteristics};
    }
    if (nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) return false;
    const auto directory = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!directory.VirtualAddress || directory.Size < sizeof(RUNTIME_FUNCTION)
        || directory.VirtualAddress >= image.size || directory.Size > image.size - directory.VirtualAddress)
        return false;
    image.functions.resize(directory.Size / sizeof(RUNTIME_FUNCTION));
    return provider_image::SafeCopy(image.functions.data(),
        reinterpret_cast<const void*>(image.base + directory.VirtualAddress),
        image.functions.size() * sizeof(RUNTIME_FUNCTION));
}

inline const Section* SectionOf(const Image& image, uint32_t rva, uint32_t bytes) noexcept
{
    for (uint32_t i = 0; i < image.sectionCount; ++i)
    {
        const Section& s = image.sections[i];
        if (rva >= s.rva && rva - s.rva < s.size && bytes <= s.size - (rva - s.rva)) return &s;
    }
    return nullptr;
}

inline bool Code(const Image& image, uint32_t rva, uint32_t bytes) noexcept
{
    const Section* s = SectionOf(image, rva, bytes);
    return s && (s->characteristics & IMAGE_SCN_MEM_EXECUTE);
}

// The exception-table entry whose range holds rva (a chunk), and the primary entry its unwind chain ends at.
struct Chunk
{
    uint32_t begin = 0, end = 0, primary = 0;
};

inline bool ChunkOf(const Image& image, uint32_t rva, Chunk& chunk)
{
    const auto& table = image.functions;
    auto it = std::upper_bound(table.begin(), table.end(), rva,
        [](uint32_t value, const RUNTIME_FUNCTION& f) { return value < f.BeginAddress; });
    if (it == table.begin()) return false;
    --it;
    if (rva < it->BeginAddress || rva >= it->EndAddress || !Code(image, it->BeginAddress, it->EndAddress - it->BeginAddress))
        return false;
    chunk = {it->BeginAddress, it->EndAddress, it->BeginAddress};
    RUNTIME_FUNCTION f = *it;
    for (int depth = 0; depth < 8; ++depth)
    {
        uint8_t unwind[4]{};
        if (f.UnwindData >= image.size || !provider_image::SafeCopy(unwind,
                reinterpret_cast<const void*>(image.base + f.UnwindData), sizeof(unwind))) return false;
        if (!((unwind[0] >> 3) & UNW_FLAG_CHAININFO)) return true;
        const uint32_t codes = (uint32_t(unwind[2]) + 1) & ~1u;
        RUNTIME_FUNCTION parent{};
        if (!provider_image::SafeRead(image.base + f.UnwindData + 4 + codes * 2, parent)) return false;
        chunk.primary = parent.BeginAddress;
        f = parent;
    }
    return false;
}

// The function holding rva: its primary entry through the chained entry holding rva, when those entries are
// contiguous (MSVC's shrink-wrapped parts, as readDRSKeys in every traced build).
struct Range
{
    uint32_t begin = 0, end = 0;
};

inline bool FunctionOf(const Image& image, uint32_t rva, Range& range)
{
    Chunk chunk{};
    if (!ChunkOf(image, rva, chunk)) return false;
    uint32_t at = chunk.primary;
    for (int parts = 0; at != chunk.begin; ++parts)
    {
        Chunk part{};
        if (parts >= 64 || !ChunkOf(image, at, part) || part.begin != at || part.primary != chunk.primary
            || part.end <= at || part.end > chunk.begin) return false;
        at = part.end;
    }
    range = {chunk.primary, chunk.end};
    return true;
}

// Copies [begin, end) of code and walks it instruction by instruction; visit(rva, instruction) returns false to
// stop. False when decoding fails or the walk does not land on `stop` (when one is given).
template <typename Visit>
bool Walk(const Image& image, uint32_t begin, uint32_t end, uint32_t stop, Visit&& visit)
{
    if (end <= begin || !Code(image, begin, end - begin)) return false;
    std::vector<uint8_t> bytes(end - begin + 16, 0xcc);
    if (!provider_image::SafeCopy(bytes.data(), reinterpret_cast<const void*>(image.base + begin), end - begin))
        return false;
    uint32_t at = begin;
    while (at < end)
    {
        if (stop && at == stop) return true;
        if (stop && at > stop) return false;
        hde64s in{};
        const unsigned length = hde64_disasm(bytes.data() + (at - begin), &in);
        if (!length || (in.flags & F_ERROR)) return false;
        if (!visit(at, in)) return true;
        at += length;
    }
    return !stop;
}

inline uint32_t Reg(const hde64s& in) noexcept { return in.modrm_reg + (in.rex_r ? 8u : 0u); }
inline uint32_t Rm(const hde64s& in) noexcept { return in.modrm_rm + (in.rex_b ? 8u : 0u); }
inline int32_t Disp(const hde64s& in) noexcept
{
    return in.modrm_mod == 1 ? static_cast<int8_t>(in.disp.disp8) : static_cast<int32_t>(in.disp.disp32);
}
constexpr uint32_t kRcx = 1;
}

// Structural decode of one mapped sl.dlss_g image (process memory only; nothing is written).
inline Layout Decode(HMODULE module) noexcept
{
    using namespace detail;
    Layout layout{};
    try
    {
        Image image{};
        if (!module || !ReadImage(module, image)) return layout;
        // The key's one load site, `mov edx, 0x10562D0F`.
        static constexpr uint8_t kKey[] = {0xba, 0x0f, 0x2d, 0x56, 0x10};
        uint32_t site = 0, sites = 0;
        for (uint32_t i = 0; i < image.sectionCount; ++i)
        {
            const Section& s = image.sections[i];
            if (!(s.characteristics & IMAGE_SCN_MEM_EXECUTE) || s.size < sizeof(kKey)) continue;
            std::vector<uint8_t> bytes(s.size);
            if (!provider_image::SafeCopy(bytes.data(), reinterpret_cast<const void*>(image.base + s.rva), s.size))
                return layout;
            for (uint32_t k = 0; k + sizeof(kKey) <= s.size; ++k)
                if (std::memcmp(bytes.data() + k, kKey, sizeof(kKey)) == 0) { site = s.rva + k; ++sites; }
        }
        layout.failure = sites == 0 ? Failure::eNoKey : Failure::eKeySite;
        if (sites != 1) return layout;
        // readDRSKeys: its keys-read byte from its first compare, then the walk to the key and past its read.
        layout.failure = Failure::eFunction;
        Range function{};
        if (!FunctionOf(image, site, function)) return layout;
        bool latchSeen = false;
        uint32_t latch = 0, instructions = 0;
        if (!Walk(image, function.begin, function.end, site, [&](uint32_t, const hde64s& in) {
                if (!latchSeen && ++instructions <= 8 && in.opcode == 0x80 && in.modrm_reg == 7
                    && in.modrm_mod == 1 && Rm(in) == kRcx && in.modrm_rm != 4 && in.imm.imm8 == 0)
                {
                    latchSeen = true;
                    latch = in.disp.disp8;
                }
                return true;
            })) return layout;
        uint32_t base = UINT32_MAX, step = 0;
        bool called = false;
        int32_t store = -1;
        Failure afterKey = Failure::eKeyCall;
        if (!Walk(image, site, function.end, 0, [&](uint32_t, const hde64s& in) {
                ++step;
                if (step == 1) return in.opcode == 0xba;                // mov edx, key
                if (step == 2)                                          // mov rcx, rB
                {
                    if (in.rex_w && in.modrm_mod == 3 && in.opcode == 0x8b && Reg(in) == kRcx) base = Rm(in);
                    else if (in.rex_w && in.modrm_mod == 3 && in.opcode == 0x89 && Rm(in) == kRcx) base = Reg(in);
                    return base != UINT32_MAX;
                }
                if (step == 3)                                          // call readSingleDRSKey
                {
                    called = in.opcode == 0xe8;
                    if (called) afterKey = Failure::eKeyStore;
                    return called;
                }
                if (step > 16 || in.opcode == 0xba || in.opcode == 0xc3 || in.opcode == 0xe8) return false;
                if (in.rex_w && in.opcode == 0x89 && (in.modrm_mod == 1 || in.modrm_mod == 2)
                    && in.modrm_rm != 4 && Rm(in) == base)
                {
                    store = Disp(in);
                    return false;
                }
                return true;
            })) return layout;
        if (!called || base == UINT32_MAX || store < 0)
        {
            layout.failure = afterKey;
            return layout;
        }
        if (!latchSeen)
        {
            layout.failure = Failure::eLatch;
            return layout;
        }
        // Its one direct caller, `lea rcx, [rCtx+block]; call readDRSKeys`.
        layout.failure = Failure::eCaller;
        uint32_t call = 0, calls = 0;
        for (uint32_t i = 0; i < image.sectionCount; ++i)
        {
            const Section& s = image.sections[i];
            if (!(s.characteristics & IMAGE_SCN_MEM_EXECUTE) || s.size < 5) continue;
            std::vector<uint8_t> bytes(s.size);
            if (!provider_image::SafeCopy(bytes.data(), reinterpret_cast<const void*>(image.base + s.rva), s.size))
                return layout;
            for (uint32_t k = 0; k + 5 <= s.size; ++k)
            {
                if (bytes[k] != 0xe8) continue;
                int32_t relative = 0;
                std::memcpy(&relative, bytes.data() + k + 1, sizeof(relative));
                if (static_cast<int64_t>(s.rva) + k + 5 + relative == static_cast<int64_t>(function.begin))
                {
                    call = s.rva + k;
                    ++calls;
                }
            }
        }
        if (calls != 1) return layout;
        layout.failure = Failure::eCallerLea;
        Range caller{};
        if (!FunctionOf(image, call, caller)) return layout;
        hde64s previous{};
        bool havePrevious = false;
        if (!Walk(image, caller.begin, caller.end, call, [&](uint32_t, const hde64s& in) {
                previous = in;
                havePrevious = true;
                return true;
            }) || !havePrevious) return layout;
        if (!(previous.rex_w && previous.opcode == 0x8d && previous.modrm_mod == 2 && Reg(previous) == kRcx
                && previous.modrm_rm != 4 && previous.disp.disp32 < 0x100000)) return layout;
        const uint32_t context = Rm(previous);
        const uint32_t block = previous.disp.disp32;
        // rCtx's global: every `mov rCtx, [rip+disp32]` in the caller up to the end of the part holding the call
        // names the same one.
        layout.failure = Failure::eSlot;
        uint32_t slot = 0;
        bool conflict = false;
        const auto loads = [&](uint32_t at, const hde64s& in) {
            if (in.rex_w && in.opcode == 0x8b && in.modrm_mod == 0 && in.modrm_rm == 5 && Reg(in) == context)
            {
                const uint32_t target = static_cast<uint32_t>(static_cast<int64_t>(at) + in.len
                    + static_cast<int32_t>(in.disp.disp32));
                if (slot && slot != target) conflict = true;
                slot = target;
            }
            return true;
        };
        if (!Walk(image, caller.begin, caller.end, 0, loads) || !slot || conflict) return layout;
        layout.failure = Failure::eSlotRegion;
        const Section* data = SectionOf(image, slot, sizeof(uintptr_t));
        if (!data || (slot & 7) || !(data->characteristics & IMAGE_SCN_MEM_WRITE)
            || (data->characteristics & IMAGE_SCN_MEM_EXECUTE)) return layout;
        layout.slotRva = slot;
        layout.block = block;
        layout.value = static_cast<uint32_t>(store);
        layout.latch = latch;
        layout.failure = Failure::eNone;
        return layout;
    }
    catch (...)
    {
        layout.failure = Failure::eImage;
        return layout;
    }
}

struct Result
{
    Failure failure = Failure::eContext;
    uintptr_t context = 0;
    uint32_t before = 0;
    uint32_t after = 0;
};

namespace detail
{
inline bool Writable(HMODULE module, uintptr_t address, size_t bytes) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    if (!address || bytes > UINTPTR_MAX - address
        || VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)
        || memory.State != MEM_COMMIT || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        || (memory.Protect & 0xff) != PAGE_READWRITE
        || !(memory.Type == MEM_PRIVATE || (memory.Type == MEM_IMAGE && memory.AllocationBase == module)))
        return false;
    const auto begin = reinterpret_cast<uintptr_t>(memory.BaseAddress);
    return address - begin < memory.RegionSize && bytes <= memory.RegionSize - (address - begin);
}

inline bool Exchange(volatile LONG* target, LONG value, LONG expected, LONG& prior) noexcept
{
    __try
    {
        prior = InterlockedCompareExchange(target, value, expected);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
}

// Sets the limit to `value` generated frames when the context holds exactly what we left there: its keys read, the
// limit set, and a value in `accepted` (bit n: n generated frames). The caller holds a loader reference on the image
// and keeps Streamline's slShutdown out (patcher.cpp gInventoryPassMutex).
inline Result Write(HMODULE module, const Layout& layout, uint32_t accepted, uint32_t value) noexcept
{
    Result result{};
    if (!layout || !module || value == 0 || value > 31)
        return result;
    const uintptr_t base = reinterpret_cast<uintptr_t>(module);
    uintptr_t context = 0;
    if (!provider_image::SafeRead(base + layout.slotRva, context)) return result;
    if (!context)
    {
        result.failure = Failure::eNoContext;
        return result;
    }
    if (context & 7) return result;
    result.context = context;
    const uintptr_t block = context + layout.block;
    const uint32_t span = std::max(layout.value + 8, layout.latch + 1);
    if (block < context || !detail::Writable(module, block, span) || ((block + layout.value) & 3)) return result;
    uint8_t keysRead = 0, set = 0;
    uint32_t current = 0;
    if (!provider_image::SafeRead(block + layout.latch, keysRead)
        || !provider_image::SafeRead(block + layout.value + 4, set)
        || !provider_image::SafeRead(block + layout.value, current)) return result;
    result.before = current;
    if (keysRead != 1) { result.failure = Failure::eNotRead; return result; }
    if (set != 1) { result.failure = Failure::eNotSet; return result; }
    if (current == 0 || current > 31 || !(accepted & (1u << current)))
    {
        result.failure = Failure::eUnexpected;
        return result;
    }
    if (current != value)
    {
        LONG prior = 0;
        if (!detail::Exchange(reinterpret_cast<volatile LONG*>(block + layout.value), static_cast<LONG>(value),
                static_cast<LONG>(current), prior))
        {
            result.failure = Failure::eContext;
            return result;
        }
        if (static_cast<uint32_t>(prior) != current)
        {
            result.before = static_cast<uint32_t>(prior);
            result.failure = Failure::eExchange;
            return result;
        }
    }
    uint32_t readBack = 0;
    if (!provider_image::SafeRead(block + layout.value, readBack) || readBack != value)
    {
        result.after = readBack;
        result.failure = Failure::eReadback;
        return result;
    }
    result.after = readBack;
    result.failure = Failure::eNone;
    return result;
}
}
