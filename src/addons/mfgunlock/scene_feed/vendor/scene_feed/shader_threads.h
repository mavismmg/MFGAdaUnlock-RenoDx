#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace scene_feed::shader_threads
{
constexpr uint32_t FourCC(char a, char b, char c, char d) noexcept
{
    return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
}

inline uint32_t ReadWord(const uint8_t* at) noexcept
{
    uint32_t value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
}

// A DXBC container's part by its four-character code, and its size. Null: no such part, or not a container.
inline const uint8_t* FindPart(const void* code, size_t size, uint32_t name, uint32_t& partSize) noexcept
{
    partSize = 0;
    const uint8_t* const bytes = static_cast<const uint8_t*>(code);
    if (!bytes || size < 32 || ReadWord(bytes) != FourCC('D', 'X', 'B', 'C')) return nullptr;
    const size_t declared = ReadWord(bytes + 24);
    if (declared < 32 || declared > size) return nullptr;
    const size_t limit = declared;
    const uint32_t parts = ReadWord(bytes + 28);
    if (parts > 4096 || 32 + size_t(parts) * 4 > limit) return nullptr;
    for (uint32_t index = 0; index < parts; ++index)
    {
        const size_t offset = ReadWord(bytes + 32 + size_t(index) * 4);
        if (offset < 32 + size_t(parts) * 4 || offset > limit - 8) continue;
        const size_t length = ReadWord(bytes + offset + 4);
        if (ReadWord(bytes + offset) != name || length > limit - (offset + 8)) continue;
        partSize = uint32_t(length);
        return bytes + offset + 8;
    }
    return nullptr;
}

// D3D11 and D3D12 report group counts at Dispatch, not the number of pixels.
// A zero triple means that the shader predates observation or carries no size.
struct Group
{
    uint32_t x = 0, y = 0, z = 0;
    bool operator==(const Group&) const noexcept = default;
    bool Missing() const noexcept { return !(x || y || z); }
    bool Valid() const noexcept
    {
        return x && x <= 1024 && y && y <= 1024 && z && z <= 64 && x * y * z <= 1024;
    }
    bool Covers(uint32_t nx, uint32_t ny, uint32_t width, uint32_t height) const noexcept
    {
        return Valid() && z == 1 && width && height
            && nx == 1 + (width - 1) / x && ny == 1 + (height - 1) / y;
    }
};

inline constexpr Group kInvalid{0, 0, 1};
inline Group Read(const void* code, size_t size) noexcept
{
    uint32_t length = 0;
    if (const auto* psv = FindPart(code, size, FourCC('P','S','V','0'), length)) {
        if (length < 4) return kInvalid;
        const auto info = ReadWord(psv);
        if (info > length - 4) return kInvalid;
        // DxilPipelineStateValidation.h. RuntimeInfo0 is 24 bytes. Info1
        // adds the shader stage and signature counts, Info2 the three sizes.
        if (info < 48) return {};
        if (psv[4 + 24] != 5) return kInvalid;
        Group result{ReadWord(psv + 40),ReadWord(psv + 44),ReadWord(psv + 48)};
        return result.Valid() ? result : kInvalid;
    }

    // D3D12TokenizedProgramFormat.hpp, SM5. Skip by instruction length, never
    // search raw words for an opcode (constants can contain the same bits).
    const auto* part = FindPart(code, size, FourCC('S','H','E','X'), length);
    if (!part) part = FindPart(code, size, FourCC('S','H','D','R'), length);
    if (!part) return {};
    if (length < 8 || length % 4 || (ReadWord(part) >> 16) != 5) return kInvalid;
    const auto words = ReadWord(part + 4);
    if (words != length / 4) return kInvalid;
    const auto word = [part](uint32_t i) { return ReadWord(part + 4 * size_t(i)); };
    for (uint32_t at = 2, steps = 0; at < words && steps < 4096; ++steps) {
        const auto token = word(at);
        const uint32_t opcode = token & 0x7ff;
        uint32_t count = (token >> 24) & 0x7f;
        if (opcode == 53) { // CUSTOMDATA
            if (words - at < 2) return kInvalid;
            count = word(at + 1);
            if (count < 2) return kInvalid;
        }
        if (!count || count > words - at) return kInvalid;
        if (opcode == 155) { // DCL_THREAD_GROUP
            if (count != 4 || (token >> 31)) return kInvalid;
            Group result{word(at+1),word(at+2),word(at+3)};
            return result.Valid() ? result : kInvalid;
        }
        at += count;
    }
    return kInvalid;
}
}
