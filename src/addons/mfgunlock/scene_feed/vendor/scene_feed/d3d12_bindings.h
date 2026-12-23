#pragma once
// SceneFeed live, DirectX 12 (V1.8 d3d12taa.1): what a pass reads and writes, from the root signature it runs with and
// the registers its shader declares. In Direct3D 12 a shader's textures reach it through descriptor tables, whose shape
// only the root signature knows, and a table's ranges may hold more descriptors than the shader uses (what is left over
// from another pass in a descriptor ring among them). So the observer reads the shader's own declarations as well:
//   - DXIL (shader model 6): the PSV0 part every validated container carries, one record per resource range;
//   - DXBC (shader model 5.x): the RDEF reflection part, or the declarations at the head of the program itself where the
//     shader was built without it, as Unreal Engine's are (V1.8.1).
// A shader that has none of them is read through every range its root signature declares (the fallback).
//
// Pure functions over bytes and descriptions, with no device and no list, so tests/scene_feed/live_policy_tests.cpp
// checks them on the CPU.
#include "scene_feed/shader_threads.h"
#include <Windows.h>
#include <d3d12.h>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace scene_feed::d3d12_bindings
{
// Device2 and Library1 describe a PSO as an array of individually pointer-aligned
// (type, value) pairs. The value has its own natural alignment. Inspect only a
// successful call, never change the stream, and never keep pointers into it.
template<class T> struct StreamField
{
    UINT type;
    T value;
};
template<class T> union StreamSlot
{
    StreamField<T> field;
    void* alignment;
};

inline size_t StreamBytes(UINT type) noexcept
{
    switch (type)
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return sizeof(StreamSlot<ID3D12RootSignature*>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return sizeof(StreamSlot<D3D12_SHADER_BYTECODE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return sizeof(StreamSlot<D3D12_STREAM_OUTPUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return sizeof(StreamSlot<D3D12_BLEND_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return sizeof(StreamSlot<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return sizeof(StreamSlot<D3D12_RASTERIZER_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return sizeof(StreamSlot<D3D12_DEPTH_STENCIL_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return sizeof(StreamSlot<D3D12_INPUT_LAYOUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: return sizeof(StreamSlot<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: return sizeof(StreamSlot<D3D12_PRIMITIVE_TOPOLOGY_TYPE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return sizeof(StreamSlot<D3D12_RT_FORMAT_ARRAY>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return sizeof(StreamSlot<DXGI_FORMAT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return sizeof(StreamSlot<DXGI_SAMPLE_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return sizeof(StreamSlot<D3D12_CACHED_PIPELINE_STATE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return sizeof(StreamSlot<D3D12_PIPELINE_STATE_FLAGS>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return sizeof(StreamSlot<D3D12_DEPTH_STENCIL_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return sizeof(StreamSlot<D3D12_VIEW_INSTANCING_DESC>);
#if D3D12_SDK_VERSION >= 617
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: return sizeof(StreamSlot<D3D12_DEPTH_STENCIL_DESC2>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: return sizeof(StreamSlot<D3D12_RASTERIZER_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: return sizeof(StreamSlot<D3D12_RASTERIZER_DESC2>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SERIALIZED_ROOT_SIGNATURE: return sizeof(StreamSlot<D3D12_SERIALIZED_ROOT_SIGNATURE_DESC>);
#endif
    default: return 0;
    }
}

// Only the active compute shader or the pixel shader of a graphics/mesh pass.
// Helpers often emit all stages with empty descriptions for the unused stages.
// Reject an unknown tail too: a partial walk does not establish a unique stage.
inline bool StreamShader(const D3D12_PIPELINE_STATE_STREAM_DESC& desc, D3D12_SHADER_BYTECODE& shader, bool& compute) noexcept
{
    shader = {};
    compute = false;
    const auto* bytes = static_cast<const uint8_t*>(desc.pPipelineStateSubobjectStream);
    if (!bytes || uintptr_t(bytes) % alignof(void*) || !desc.SizeInBytes || desc.SizeInBytes > 65536) return false;
    D3D12_SHADER_BYTECODE ps{}, cs{};
    bool vertex = false, mesh = false;
    uint32_t seen = 0;
    for (size_t at = 0; at < desc.SizeInBytes;)
    {
        const size_t available = desc.SizeInBytes - at;
        if (available < sizeof(UINT)) return false;
        UINT type = 0;
        std::memcpy(&type, bytes + at, sizeof(type));
        const size_t size = StreamBytes(type);
        if (!size || size > available || type >= 32 || (seen & (1u << type))) return false;
        seen |= 1u << type;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS
            || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS)
        {
            D3D12_SHADER_BYTECODE code{};
            std::memcpy(&code, bytes + at + offsetof(StreamField<D3D12_SHADER_BYTECODE>, value), sizeof(code));
            if ((code.pShaderBytecode != nullptr) != (code.BytecodeLength != 0)) return false;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) cs = code;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) ps = code;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) vertex = code.pShaderBytecode != nullptr;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) mesh = code.pShaderBytecode != nullptr;
        }
        at += size;
    }
    if (cs.pShaderBytecode)
    {
        if (vertex || mesh || ps.pShaderBytecode) return false;
        compute = true;
        shader = cs;
    }
    else
    {
        if (vertex == mesh || !ps.pShaderBytecode) return false;
        shader = ps;
    }
    return true;
}

// A shader register's class: b, t or u.
enum class Register : uint8_t { eNone = 0, eConstants = 1, eRead = 2, eWrite = 3 };

// One range of registers a shader declares, `lower` to `upper` inclusive (UINT32_MAX: unbounded) in `space`.
struct ShaderRegisters
{
    Register kind = Register::eNone;
    uint32_t space = 0, lower = 0, upper = 0;
};

using shader_threads::FourCC;
using shader_threads::ReadWord;
using shader_threads::FindPart;

// PSV0's resource type (DxilPipelineStateValidation.h PSVResourceType): 1 sampler, 2 constant buffer, 3-5 read
// (typed, raw, structured), 6-9 written (typed, raw, structured, structured with a counter). False: a type this does
// not know, which makes the caller fall back to the root signature's ranges.
inline bool PsvKind(uint32_t type, Register& kind) noexcept
{
    switch (type)
    {
    case 0: case 1: kind = Register::eNone; return true;
    case 2: kind = Register::eConstants; return true;
    case 3: case 4: case 5: kind = Register::eRead; return true;
    case 6: case 7: case 8: case 9: kind = Register::eWrite; return true;
    default: return false;
    }
}

// The PSV0 part: its runtime information (of the size its first word says), the resource count, the size of one
// resource record (16 bytes or more: type, space, lower bound, upper bound first), and the records.
inline bool ReadPsv(const uint8_t* part, uint32_t size, ShaderRegisters* out, uint32_t room, uint32_t& count) noexcept
{
    count = 0;
    if (!part || size < 4) return false;
    const size_t info = ReadWord(part);
    size_t at = 4 + info;
    if (info > size || at + 4 > size) return false;
    const uint32_t resources = ReadWord(part + at);
    at += 4;
    if (!resources) return true;
    if (at + 4 > size) return false;
    const size_t stride = ReadWord(part + at);
    at += 4;
    if (stride < 16 || resources > 4096 || at + stride * resources > size) return false;
    for (uint32_t index = 0; index < resources; ++index)
    {
        const uint8_t* const record = part + at + stride * index;
        Register kind = Register::eNone;
        if (!PsvKind(ReadWord(record), kind)) return false;
        if (kind == Register::eNone) continue;
        if (count >= room) return false;
        out[count++] = ShaderRegisters{kind, ReadWord(record + 4), ReadWord(record + 8), ReadWord(record + 12)};
    }
    return true;
}

// RDEF's input type (D3D_SHADER_INPUT_TYPE). False: one this does not know.
inline bool RdefKind(uint32_t type, Register& kind) noexcept
{
    switch (type)
    {
    case 0: kind = Register::eConstants; return true;                          // cbuffer
    case 3: kind = Register::eNone; return true;                               // sampler
    case 1: case 2: case 5: case 7: case 12: kind = Register::eRead; return true;   // tbuffer, texture, structured, byte address, BVH
    case 4: case 6: case 8: case 9: case 10: case 11: case 13: kind = Register::eWrite; return true;
    default: return false;
    }
}

// The RDEF part: the binding count and offset at words 2 and 3, the version at bytes 16-17, and from shader model 5
// on an 'RD11' block whose fourth word is the size of one binding (32 bytes; 40 with a register space, model 5.1).
// A binding: name offset, input type, return type, dimension, samples, bind point, bind count (0: unbounded), flags,
// then the space.
inline bool ReadRdef(const uint8_t* part, uint32_t size, ShaderRegisters* out, uint32_t room, uint32_t& count) noexcept
{
    count = 0;
    if (!part || size < 28) return false;
    const uint32_t bindings = ReadWord(part + 8);
    const size_t offset = ReadWord(part + 12);
    size_t stride = 32;
    if (part[17] >= 5 && size >= 44 && ReadWord(part + 28) == FourCC('R', 'D', '1', '1'))
    {
        stride = ReadWord(part + 40);
        if (stride != 32 && stride != 40) return false;
    }
    if (bindings > 4096 || offset + stride * bindings > size) return false;
    for (uint32_t index = 0; index < bindings; ++index)
    {
        const uint8_t* const record = part + offset + stride * index;
        Register kind = Register::eNone;
        if (!RdefKind(ReadWord(record + 4), kind)) return false;
        if (kind == Register::eNone) continue;
        if (count >= room) return false;
        const uint32_t lower = ReadWord(record + 20), span = ReadWord(record + 24);
        const uint32_t upper = span ? lower + span - 1 : UINT32_MAX;
        out[count++] = ShaderRegisters{kind, stride >= 40 ? ReadWord(record + 32) : 0u, lower, upper};
    }
    return true;
}

// The names of what a shader reads and writes, one space between them, where it was built with its reflection (RDEF; a
// DXIL shader carries none here). For the log only: they tell an upscaler built into the engine by its own words.
inline void ReadNames(const void* code, size_t size, char* out, size_t room) noexcept
{
    if (!out || !room) return;
    out[0] = 0;
    uint32_t length = 0;
    const uint8_t* const part = FindPart(code, size, FourCC('R', 'D', 'E', 'F'), length);
    if (!part || length < 28) return;
    const uint32_t bindings = ReadWord(part + 8);
    const size_t offset = ReadWord(part + 12);
    size_t stride = 32;
    if (part[17] >= 5 && length >= 44 && ReadWord(part + 28) == FourCC('R', 'D', '1', '1')) stride = ReadWord(part + 40);
    if ((stride != 32 && stride != 40) || bindings > 4096 || offset + stride * bindings > length) return;
    size_t used = 0;
    for (uint32_t index = 0; index < bindings; ++index)
    {
        const uint8_t* const record = part + offset + stride * index;
        Register kind = Register::eNone;
        if (!RdefKind(ReadWord(record + 4), kind) || (kind != Register::eRead && kind != Register::eWrite)) continue;
        const size_t name = ReadWord(record);
        if (name >= length) continue;
        size_t count = 0;
        while (name + count < length && part[name + count] > 32 && part[name + count] < 127) ++count;
        if (!count || name + count >= length || part[name + count]) continue;
        if (used + count + 2 > room) return;
        if (used) out[used++] = ' ';
        std::memcpy(out + used, part + name, count);
        used += count;
        out[used] = 0;
    }
}

// V1.8.1: the declarations a DXBC program starts with (SHEX or SHDR; d3d11TokenizedProgramFormat.hpp), which no build
// setting leaves out. Each is an opcode with its length in words, the register's operand (its index as an immediate; from
// shader model 5.1 on an identifier, the first and the last register), what is particular to it, and from 5.1 on the
// register space as its last word. The first instruction ends them.
inline bool ReadTokens(const uint8_t* part, uint32_t size, ShaderRegisters* out, uint32_t room, uint32_t& count) noexcept
{
    count = 0;
    if (!part || size < 8 || size % 4) return false;
    const uint32_t version = ReadWord(part), words = ReadWord(part + 4);
    const uint32_t major = (version >> 4) & 15;
    if ((major != 4 && major != 5) || words < 2 || words > size / 4) return false;
    const bool spaced = major == 5 && (version & 15) >= 1;
    const auto word = [part](uint32_t at) { return ReadWord(part + 4 * size_t(at)); };
    for (uint32_t at = 2; at < words;)
    {
        const uint32_t token = word(at), opcode = token & 0x7ff;
        uint32_t length = (token >> 24) & 0x7f;
        if (opcode == 53)   // custom data (an immediate constant buffer): its length is the next word
        {
            if (words - at < 2) return false;
            length = word(at + 1);
            if (length < 2) return false;
        }
        else if (!(opcode >= 88 && opcode <= 106) && !(opcode >= 143 && opcode <= 162)) return true;   // an instruction
        if (!length || length > words - at) return false;
        Register kind = Register::eNone;
        if (opcode == 88 || opcode == 161 || opcode == 162) kind = Register::eRead;
        else if (opcode == 89) kind = Register::eConstants;
        else if (opcode >= 156 && opcode <= 158) kind = Register::eWrite;
        if (kind != Register::eNone)
        {
            if ((token >> 31) || length < 3) return false;
            const uint32_t operand = word(at + 1), indices = (operand >> 20) & 3;
            if (operand >> 22) return false;   // an index that is no immediate, or an extended operand
            if (2 + indices > length || count >= room) return false;
            if (spaced)
            {
                if (indices != 3 || length < 6) return false;
                out[count++] = ShaderRegisters{kind, word(at + length - 1), word(at + 3), word(at + 4)};
            }
            else
            {
                if (!indices) return false;
                out[count++] = ShaderRegisters{kind, 0u, word(at + 2), word(at + 2)};
            }
        }
        at += length;
    }
    return true;
}

// The registers a shader's bytecode declares: PSV0, else RDEF, else its program. False: none is there or readable.
inline bool ReadShader(const void* code, size_t size, ShaderRegisters* out, uint32_t room, uint32_t& count) noexcept
{
    count = 0;
    uint32_t partSize = 0;
    if (const uint8_t* const psv = FindPart(code, size, FourCC('P', 'S', 'V', '0'), partSize))
        if (ReadPsv(psv, partSize, out, room, count)) return true;
    if (const uint8_t* const rdef = FindPart(code, size, FourCC('R', 'D', 'E', 'F'), partSize))
        if (ReadRdef(rdef, partSize, out, room, count)) return true;
    const uint8_t* program = FindPart(code, size, FourCC('S', 'H', 'E', 'X'), partSize);
    if (!program) program = FindPart(code, size, FourCC('S', 'H', 'D', 'R'), partSize);
    if (program && ReadTokens(program, partSize, out, room, count)) return true;
    count = 0;
    return false;
}

// ---- the root signature ----
// One descriptor range of a table: `count` registers from `base` in `space` (UINT32_MAX: unbounded), at `offset`
// descriptors from the table's start.
struct RootRange
{
    Register kind = Register::eNone;
    uint32_t space = 0, base = 0, count = 0, offset = 0;
};

enum class Parameter : uint8_t { eTable = 0, eConstants = 1, eConstantBuffer = 2, eRead = 3, eWrite = 4 };

struct RootParameter
{
    Parameter type = Parameter::eTable;
    D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_ALL;
    uint32_t firstRange = 0, rangeCount = 0;       // a table's, in RootLayout::ranges
    uint32_t space = 0, reg = 0;                   // a root descriptor's or root constants' register
    uint32_t values = 0, valueOffset = 0;          // root constants: how many 32-bit values, and where in the pool
};

// What a root signature asks for, in the order of its parameters. `values`: 32-bit root constants in all.
struct RootLayout
{
    std::vector<RootParameter> parameters;
    std::vector<RootRange> ranges;
    uint32_t values = 0;
};

inline Register RangeKind(D3D12_DESCRIPTOR_RANGE_TYPE type) noexcept
{
    switch (type)
    {
    case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: return Register::eRead;
    case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: return Register::eWrite;
    case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: return Register::eConstants;
    default: return Register::eNone;
    }
}

// A table's ranges with their offsets settled (D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND follows the range before it).
// False: a range follows an unbounded one by appending, which no table can mean.
template<class Range> bool AddTable(RootLayout& layout, RootParameter& parameter, const Range* ranges, UINT count)
{
    parameter.firstRange = uint32_t(layout.ranges.size());
    parameter.rangeCount = 0;
    uint64_t next = 0;
    bool open = false;   // the range before was unbounded
    for (UINT index = 0; index < count; ++index)
    {
        const Range& range = ranges[index];
        const bool unbounded = range.NumDescriptors == UINT_MAX;
        uint64_t offset = range.OffsetInDescriptorsFromTableStart;
        if (range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
        {
            if (open) return false;
            offset = next;
        }
        if (offset > UINT32_MAX) return false;
        open = unbounded;
        next = unbounded ? next : offset + range.NumDescriptors;
        const Register kind = RangeKind(range.RangeType);
        if (kind == Register::eNone) continue;   // samplers: a table of its own heap
        layout.ranges.push_back(RootRange{kind, range.RegisterSpace, range.BaseShaderRegister,
            unbounded ? UINT32_MAX : uint32_t(range.NumDescriptors), uint32_t(offset)});
        ++parameter.rangeCount;
    }
    return true;
}

template<class Desc> bool BuildLayoutOf(const Desc& desc, RootLayout& out)
{
    out = RootLayout{};
    if (desc.NumParameters > 64 || (desc.NumParameters && !desc.pParameters)) return false;
    out.parameters.reserve(desc.NumParameters);
    for (UINT index = 0; index < desc.NumParameters; ++index)
    {
        const auto& source = desc.pParameters[index];
        RootParameter parameter;
        parameter.visibility = source.ShaderVisibility;
        switch (source.ParameterType)
        {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
            parameter.type = Parameter::eTable;
            if (source.DescriptorTable.NumDescriptorRanges && !source.DescriptorTable.pDescriptorRanges) return false;
            if (!AddTable(out, parameter, source.DescriptorTable.pDescriptorRanges, source.DescriptorTable.NumDescriptorRanges))
                return false;
            break;
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            parameter.type = Parameter::eConstants;
            parameter.space = source.Constants.RegisterSpace;
            parameter.reg = source.Constants.ShaderRegister;
            parameter.values = source.Constants.Num32BitValues;
            parameter.valueOffset = out.values;
            out.values += source.Constants.Num32BitValues;
            if (out.values > 64) return false;
            break;
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            parameter.type = source.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? Parameter::eConstantBuffer
                : source.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? Parameter::eRead : Parameter::eWrite;
            parameter.space = source.Descriptor.RegisterSpace;
            parameter.reg = source.Descriptor.ShaderRegister;
            break;
        default:
            return false;
        }
        out.parameters.push_back(parameter);
    }
    return true;
}

// Root signature 1.0 or 1.1, as the runtime's deserializer gives it.
inline bool BuildLayout(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc, RootLayout& out)
{
    if (desc.Version == D3D_ROOT_SIGNATURE_VERSION_1_0) return BuildLayoutOf(desc.Desc_1_0, out);
    if (desc.Version == D3D_ROOT_SIGNATURE_VERSION_1_1) return BuildLayoutOf(desc.Desc_1_1, out);
    out = RootLayout{};
    return false;
}

// Whether a parameter of this visibility reaches a stage: a compute pass sees every parameter; a pixel shader the
// ones for all stages and its own.
inline bool Visible(D3D12_SHADER_VISIBILITY visibility, bool pixel) noexcept
{
    return !pixel || visibility == D3D12_SHADER_VISIBILITY_ALL || visibility == D3D12_SHADER_VISIBILITY_PIXEL;
}

// Where register `reg` of `kind` in `space` comes from: a parameter, and for a table the descriptor's offset from the
// table's start. parameter -1: nowhere (the shader cannot be read through this root signature).
struct Place
{
    int parameter = -1;
    uint32_t offset = 0;
    bool table = false;
};

inline Place Locate(const RootLayout& layout, Register kind, uint32_t space, uint32_t reg, bool pixel) noexcept
{
    for (size_t index = 0; index < layout.parameters.size(); ++index)
    {
        const RootParameter& parameter = layout.parameters[index];
        if (!Visible(parameter.visibility, pixel)) continue;
        if (parameter.type == Parameter::eTable)
        {
            for (uint32_t at = 0; at < parameter.rangeCount; ++at)
            {
                const size_t which = size_t(parameter.firstRange) + at;
                if (which >= layout.ranges.size()) break;
                const RootRange& range = layout.ranges[which];
                if (range.kind != kind || range.space != space || reg < range.base) continue;
                if (range.count != UINT32_MAX && reg - range.base >= range.count) continue;
                return Place{int(index), range.offset + (reg - range.base), true};
            }
            continue;
        }
        const Register direct = parameter.type == Parameter::eConstants || parameter.type == Parameter::eConstantBuffer
            ? Register::eConstants : parameter.type == Parameter::eRead ? Register::eRead : Register::eWrite;
        if (direct == kind && parameter.space == space && parameter.reg == reg) return Place{int(index), 0, false};
    }
    return Place{};
}
}
