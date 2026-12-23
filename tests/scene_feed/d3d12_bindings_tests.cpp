// SceneFeed live, DirectX 12 (d3d12taa.1): what a pass reads and writes, from its shader's declarations and its root
// signature (source/native/scene_feed/d3d12_bindings.h). Built /W4 /WX, C++20; no device. Exit code 0 when everything
// passed.
#pragma warning(push, 0)
#include <Windows.h>
#include <d3d12.h>
#pragma warning(pop)
#include "scene_feed/d3d12_bindings.h"
#include "d3d12_fence.h"
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

using namespace scene_feed::d3d12_bindings;

namespace
{
int gFailures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); ++gFailures; } } while (false)

// Simulate a delayed notification without submitting GPU work.
struct TestFence
{
    uint64_t completed = 0;
    uint64_t onWake = 0;
    unsigned registered = 0;
    HRESULT status = S_OK;

    uint64_t GetCompletedValue() const noexcept { return completed; }
    HRESULT SetEventOnCompletion(uint64_t, HANDLE event) noexcept
    {
        ++registered;
        if (SUCCEEDED(status)) {
            completed = onWake;
            SetEvent(event);
        }
        return status;
    }
};

void TestFenceWait()
{
    using d3d12_fence::Wait;
    TestFence fence;
    CHECK(Wait(&fence, 0, nullptr, 0));
    CHECK(!Wait(&fence, 1, nullptr, 1));
    CHECK(!Wait(&fence, UINT64_MAX, nullptr, 0));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(event != nullptr);
    if (!event) return;
    fence.onWake = 1;
    CHECK(!Wait(&fence, 2, event, 2));  // the previous wait woke us
    CHECK(fence.registered == 1);
    fence.onWake = 2;
    CHECK(Wait(&fence, 2, event, 50));
    CHECK(Wait(&fence, 1, nullptr, 0));
    fence.status = E_FAIL;
    CHECK(!Wait(&fence, 3, event, 50));
    fence.status = S_OK;
    fence.onWake = UINT64_MAX;
    CHECK(!Wait(&fence, 3, event, 50));
    CHECK(!Wait(&fence, 0, event, 50)); // even an unused slot cannot run on a removed device
    CHECK(fence.registered == 4);
    CloseHandle(event);
}

void Put(std::vector<uint8_t>& bytes, size_t at, uint32_t value)
{
    if (bytes.size() < at + 4) bytes.resize(at + 4);
    std::memcpy(bytes.data() + at, &value, sizeof(value));
}

// A DXBC container holding one part.
std::vector<uint8_t> Container(uint32_t name, const std::vector<uint8_t>& part)
{
    std::vector<uint8_t> bytes(44 + part.size());
    std::memcpy(bytes.data(), "DXBC", 4);
    Put(bytes, 24, uint32_t(bytes.size()));
    Put(bytes, 28, 1);
    Put(bytes, 32, 36);
    Put(bytes, 36, name);
    Put(bytes, 40, uint32_t(part.size()));
    if (!part.empty()) std::memcpy(bytes.data() + 44, part.data(), part.size());
    return bytes;
}

bool Same(const ShaderRegisters& registers, Register kind, uint32_t space, uint32_t lower, uint32_t upper)
{
    return registers.kind == kind && registers.space == space && registers.lower == lower && registers.upper == upper;
}

// PSV0, as a DXIL container carries it: runtime information of the size its first word says, then the resources.
void TestStream()
{
    // A scalar payload sits next to its tag, whereas shader bytecode
    // starts at the next pointer boundary. Use independent SDK-shaped pairs.
    struct alignas(void*) Stage { UINT tag; D3D12_SHADER_BYTECODE shader; };
    struct alignas(void*) Mask { UINT tag; UINT mask; };
    struct alignas(void*) Formats { UINT tag; D3D12_RT_FORMAT_ARRAY formats; };
    struct alignas(void*) Samples { UINT tag; DXGI_SAMPLE_DESC samples; UINT padding; };
    struct Stream { Mask mask; Stage vs; Formats formats; Stage ps; Samples samples; Stage cs; Mask node; };
    uint32_t vs = 1, ps = 2, cs = 3;
    Stream stream{};
    stream.mask = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, ~0u};
    stream.vs = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, {&vs, sizeof(vs)}};
    stream.formats.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    stream.ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {&ps, sizeof(ps)}};
    stream.samples = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, {1, 0}, 0};
    stream.cs.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
    stream.node = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, 0};
    D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    D3D12_SHADER_BYTECODE shader{};
    bool compute = true;
    CHECK(StreamShader(desc, shader, compute) && !compute && shader.pShaderBytecode == &ps && shader.BytecodeLength == sizeof(ps));
    stream.vs.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
    CHECK(StreamShader(desc, shader, compute) && !compute && shader.pShaderBytecode == &ps);
    stream.cs.shader = {&cs, sizeof(cs)};
    CHECK(!StreamShader(desc, shader, compute) && !shader.pShaderBytecode && !compute);
    stream.vs.shader = {};
    stream.ps.shader = {};
    CHECK(StreamShader(desc, shader, compute) && compute && shader.pShaderBytecode == &cs);
    stream.node.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK;
    CHECK(!StreamShader(desc, shader, compute) && !compute && !shader.pShaderBytecode);
    stream.node.tag = UINT_MAX;
    CHECK(!StreamShader(desc, shader, compute));
    stream.node.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK;
    desc.SizeInBytes = sizeof(stream) - 1;
    CHECK(!StreamShader(desc, shader, compute));
    desc.SizeInBytes = offsetof(Stream, cs) + sizeof(UINT);
    CHECK(!StreamShader(desc, shader, compute));
    desc.SizeInBytes = sizeof(stream);
    stream.cs.shader.BytecodeLength = 0;
    CHECK(!StreamShader(desc, shader, compute));
    stream.cs.shader = {};
    CHECK(!StreamShader(desc, shader, compute));
    desc.pPipelineStateSubobjectStream = reinterpret_cast<uint8_t*>(&stream) + 1;
    CHECK(!StreamShader(desc, shader, compute));
    desc.pPipelineStateSubobjectStream = nullptr;
    CHECK(!StreamShader(desc, shader, compute));
    desc = {SIZE_MAX, &stream};
    CHECK(!StreamShader(desc, shader, compute));
}

void TestGroupSizes()
{
    namespace groups = scene_feed::shader_threads;
    auto read = [](uint32_t type, const std::vector<uint8_t>& data) {
        const auto bytes = Container(type,data);
        return groups::Read(bytes.data(),bytes.size());
    };
    const auto psv = FourCC('P','S','V','0');
    std::vector<uint8_t> info(56);
    Put(info,0,48);
    Put(info,28,5);
    Put(info,40,16);
    Put(info,44,8);
    Put(info,48,1);
    const auto wide = read(psv,info);
    CHECK(wide.Valid() && wide.Covers(40,45,640,360) && wide.Covers(40,45,639,359));
    CHECK(!wide.Covers(39,45,640,360) && !wide.Covers(40,44,640,360));
    Put(info,48,2);
    CHECK(!read(psv,info).Covers(40,45,640,360));
    Put(info,48,65);
    CHECK(!read(psv,info).Valid());
    Put(info,0,36);
    CHECK(read(psv,info).Missing());
    Put(info,0,60);
    CHECK(!read(psv,info).Valid() && !read(psv,info).Missing());

    // A CUSTOMDATA block includes a fake declaration and must be skipped.
    std::vector<uint8_t> tokens;
    const auto shex = FourCC('S','H','E','X');
    const uint32_t declare = (4u << 24) | 155u;
    for (const uint32_t bits : {0x50050u,12u,53u,6u,declare,8u,8u,1u,declare,4u,8u,1u})
        Put(tokens,tokens.size(),bits);
    const auto narrow = read(shex,tokens);
    CHECK(narrow.Valid() && narrow.Covers(160,45,640,360) && !narrow.Covers(80,45,640,360));
    Put(tokens,12,0);
    CHECK(!read(shex,tokens).Valid());
    Put(tokens,12,6);
    Put(tokens,32,0xffffffffu);
    CHECK(!read(shex,tokens).Valid());
    Put(tokens,32,declare);
    Put(tokens,36,0xffffffffu);
    CHECK(!read(shex,tokens).Valid());
    Put(tokens,4,100u);
    CHECK(!read(shex,tokens).Valid());
    CHECK(groups::Read(nullptr,0).Missing());
}

// V1.8.1: a program without its reflection, by its own declarations.
void TestTokens()
{
    const auto program = [](std::initializer_list<uint32_t> words) {
        std::vector<uint8_t> part;
        for (const uint32_t bits : words) Put(part, part.size(), bits);
        Put(part, 4, uint32_t(part.size() / 4));
        return Container(FourCC('S', 'H', 'E', 'X'), part);
    };
    const auto op = [](uint32_t opcode, uint32_t length) { return opcode | (length << 24); };
    // Operands: the register's type at bit 12, how many indices at bit 20.
    constexpr uint32_t read1 = (7u << 12) | (1u << 20), write1 = (30u << 12) | (1u << 20), constants2 = (8u << 12) | (2u << 20),
        sampler1 = (6u << 12) | (1u << 20);
    ShaderRegisters found[8];
    uint32_t count = 0;
    const auto five = program({0x50050u, 0u,
        op(106, 1),                                     // global flags
        op(89, 4), constants2, 1u, 24u,                 // b1, 24 vectors
        op(90, 3), sampler1, 0u,                        // s0
        op(88, 4), read1, 3u, 0x5555u,                  // t3, a texture
        op(162, 4), read1, 5u, 16u,                     // t5, structured
        op(156, 4), write1, 0u, 0x5555u,                // u0
        op(157, 3), write1, 2u,                         // u2, raw
        op(155, 4), 8u, 8u, 1u,                         // the thread group
        op(54, 5), 0u, 0u, 0u, 0u,                      // an instruction ends them
        op(88, 4), read1, 9u, 0u});
    CHECK(ReadShader(five.data(), five.size(), found, 8, count) && count == 5);
    CHECK(Same(found[0], Register::eConstants, 0, 1, 1) && Same(found[1], Register::eRead, 0, 3, 3));
    CHECK(Same(found[2], Register::eRead, 0, 5, 5) && Same(found[3], Register::eWrite, 0, 0, 0) && Same(found[4], Register::eWrite, 0, 2, 2));
    CHECK(!ReadShader(five.data(), five.size(), found, 4, count) && count == 0);
    // Shader model 5.1: identifier, first and last register, and the space last.
    constexpr uint32_t read3 = (7u << 12) | (3u << 20), write3 = (30u << 12) | (3u << 20), constants3 = (8u << 12) | (3u << 20);
    const auto spaced = program({0x50051u, 0u,
        op(89, 7), constants3, 0u, 2u, 2u, 24u, 1u,
        op(88, 7), read3, 0u, 4u, UINT32_MAX, 0x5555u, 3u,
        op(157, 6), write3, 0u, 1u, 1u, 2u,
        op(62, 1)});
    CHECK(ReadShader(spaced.data(), spaced.size(), found, 8, count) && count == 3);
    CHECK(Same(found[0], Register::eConstants, 1, 2, 2) && Same(found[1], Register::eRead, 3, 4, UINT32_MAX)
        && Same(found[2], Register::eWrite, 2, 1, 1));
    // An index that is no immediate, a declaration longer than the program, and another shader model.
    const auto relative = program({0x50050u, 0u, op(88, 4), read1 | (1u << 22), 3u, 0u});
    CHECK(!ReadShader(relative.data(), relative.size(), found, 8, count) && count == 0);
    const auto cut = program({0x50050u, 0u, op(88, 40), read1, 3u, 0u});
    CHECK(!ReadShader(cut.data(), cut.size(), found, 8, count));
    const auto newer = program({0x50060u, 0u, op(88, 4), read1, 3u, 0u});
    CHECK(!ReadShader(newer.data(), newer.size(), found, 8, count));
}

void TestPsv()
{
    std::vector<uint8_t> part;
    Put(part, 0, 24);                       // the runtime information's size
    Put(part, 28, 4);                       // resources
    Put(part, 32, 16);                      // the size of one
    const uint32_t records[4][4] = {{2, 0, 0, 0}, {3, 0, 0, 3}, {6, 0, 1, 1}, {1, 0, 0, 0}};
    for (uint32_t index = 0; index < 4; ++index)
        for (uint32_t field = 0; field < 4; ++field) Put(part, 36 + index * 16 + field * 4, records[index][field]);
    const std::vector<uint8_t> code = Container(FourCC('P', 'S', 'V', '0'), part);
    ShaderRegisters found[8];
    uint32_t count = 0;
    CHECK(ReadShader(code.data(), code.size(), found, 8, count));
    CHECK(count == 3);   // the sampler is not one of them
    CHECK(Same(found[0], Register::eConstants, 0, 0, 0));
    CHECK(Same(found[1], Register::eRead, 0, 0, 3));
    CHECK(Same(found[2], Register::eWrite, 0, 1, 1));
    // Too little room: no reading (the caller falls back to the root signature's ranges).
    CHECK(!ReadShader(code.data(), code.size(), found, 2, count) && count == 0);
    // A type this does not know, and a part cut short.
    std::vector<uint8_t> strange = part;
    Put(strange, 36, 15);
    const std::vector<uint8_t> strangeCode = Container(FourCC('P', 'S', 'V', '0'), strange);
    CHECK(!ReadShader(strangeCode.data(), strangeCode.size(), found, 8, count));
    std::vector<uint8_t> cut(part.begin(), part.begin() + 60);
    const std::vector<uint8_t> cutCode = Container(FourCC('P', 'S', 'V', '0'), cut);
    CHECK(!ReadShader(cutCode.data(), cutCode.size(), found, 8, count));
    // No resources at all is a shader that reads nothing.
    std::vector<uint8_t> none;
    Put(none, 0, 24);
    Put(none, 28, 0);
    const std::vector<uint8_t> noneCode = Container(FourCC('P', 'S', 'V', '0'), none);
    CHECK(ReadShader(noneCode.data(), noneCode.size(), found, 8, count) && count == 0);
}

// RDEF of shader model 5.1: 'RD11' with 40-byte bindings that carry their space.
void TestRdef()
{
    std::vector<uint8_t> part;
    Put(part, 0, 1);                        // constant buffers
    Put(part, 8, 4);                        // bindings
    Put(part, 12, 60);                      // where they start
    Put(part, 16, 0x0501u);                 // minor 1, major 5
    Put(part, 28, FourCC('R', 'D', '1', '1'));
    Put(part, 32, 60);
    Put(part, 36, 24);
    Put(part, 40, 40);                      // the size of one binding
    // type, bind point, bind count, space
    const uint32_t bindings[4][4] = {{0, 0, 1, 0}, {2, 0, 3, 1}, {3, 0, 1, 0}, {4, 2, 0, 0}};
    for (uint32_t index = 0; index < 4; ++index)
    {
        const size_t at = 60 + size_t(index) * 40;
        Put(part, at + 4, bindings[index][0]);
        Put(part, at + 20, bindings[index][1]);
        Put(part, at + 24, bindings[index][2]);
        Put(part, at + 32, bindings[index][3]);
        Put(part, at + 36, index);
    }
    const std::vector<uint8_t> code = Container(FourCC('R', 'D', 'E', 'F'), part);
    ShaderRegisters found[8];
    uint32_t count = 0;
    CHECK(ReadShader(code.data(), code.size(), found, 8, count));
    CHECK(count == 3);
    CHECK(Same(found[0], Register::eConstants, 0, 0, 0));
    CHECK(Same(found[1], Register::eRead, 1, 0, 2));
    CHECK(Same(found[2], Register::eWrite, 0, 2, UINT32_MAX));
    // The names of what it reads and writes, in order; one that runs past the part, or no room for it, is left out.
    std::vector<uint8_t> named = part;
    const auto name = [&](uint32_t binding, const char* text) {
        Put(named, 60 + size_t(binding) * 40, uint32_t(named.size()));
        for (const char* at = text; ; ++at) { named.push_back(uint8_t(*at)); if (!*at) break; }
    };
    name(0, "cbFrame");
    name(1, "r_color");
    name(3, "rw_output");
    char names[64];
    std::vector<uint8_t> namedCode = Container(FourCC('R', 'D', 'E', 'F'), named);
    ReadNames(namedCode.data(), namedCode.size(), names, sizeof(names));
    CHECK(!std::strcmp(names, "r_color rw_output"));
    ReadNames(namedCode.data(), namedCode.size(), names, 12);
    CHECK(!std::strcmp(names, "r_color"));
    Put(named, 60 + 40, 0x7FFFFFFFu);
    namedCode = Container(FourCC('R', 'D', 'E', 'F'), named);
    ReadNames(namedCode.data(), namedCode.size(), names, sizeof(names));
    CHECK(!std::strcmp(names, "rw_output"));
    // Neither part: nothing to read.
    const std::vector<uint8_t> other = Container(FourCC('S', 'H', 'E', 'X'), part);
    CHECK(!ReadShader(other.data(), other.size(), found, 8, count));
    CHECK(!ReadShader(nullptr, 0, found, 8, count));
    const char notContainer[64] = "not a shader";
    CHECK(!ReadShader(notContainer, sizeof(notContainer), found, 8, count));
}

void Range(D3D12_DESCRIPTOR_RANGE1& range, D3D12_DESCRIPTOR_RANGE_TYPE type, UINT count, UINT base, UINT space, UINT offset)
{
    range = D3D12_DESCRIPTOR_RANGE1{};
    range.RangeType = type;
    range.NumDescriptors = count;
    range.BaseShaderRegister = base;
    range.RegisterSpace = space;
    range.OffsetInDescriptorsFromTableStart = offset;
}

bool At(const Place& place, int parameter, uint32_t offset, bool table)
{
    return place.parameter == parameter && place.offset == offset && place.table == table;
}

void TestRootLayout()
{
    D3D12_DESCRIPTOR_RANGE1 first[3], second[1];
    Range(first[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0);
    Range(first[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);
    Range(first[2], D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 8);
    Range(second[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 10, 2, 0);
    D3D12_ROOT_PARAMETER1 parameters[5]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable.NumDescriptorRanges = 3;
    parameters[0].DescriptorTable.pDescriptorRanges = first;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants.ShaderRegister = 0;
    parameters[1].Constants.Num32BitValues = 4;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[2].Descriptor.ShaderRegister = 2;
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[3].DescriptorTable.NumDescriptorRanges = 1;
    parameters[3].DescriptorTable.pDescriptorRanges = second;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[4].Constants.ShaderRegister = 3;
    parameters[4].Constants.Num32BitValues = 2;
    parameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = 5;
    desc.Desc_1_1.pParameters = parameters;
    RootLayout layout;
    CHECK(BuildLayout(desc, layout));
    CHECK(layout.parameters.size() == 5 && layout.ranges.size() == 4 && layout.values == 6);
    CHECK(layout.parameters[1].valueOffset == 0 && layout.parameters[1].values == 4);
    CHECK(layout.parameters[4].valueOffset == 4 && layout.parameters[4].values == 2);
    CHECK(layout.ranges[1].offset == 4);   // appended after the four shader resources
    CHECK(layout.ranges[3].count == UINT32_MAX);
    // Where a compute shader's registers come from.
    CHECK(At(Locate(layout, Register::eRead, 0, 2, false), 0, 2, true));
    CHECK(At(Locate(layout, Register::eWrite, 0, 0, false), 0, 4, true));
    CHECK(At(Locate(layout, Register::eConstants, 0, 1, false), 0, 8, true));
    CHECK(At(Locate(layout, Register::eConstants, 0, 0, false), 1, 0, false));
    CHECK(At(Locate(layout, Register::eConstants, 0, 2, false), 2, 0, false));
    CHECK(At(Locate(layout, Register::eRead, 2, 100, false), 3, 90, true));
    CHECK(Locate(layout, Register::eRead, 0, 4, false).parameter < 0);   // past the four
    CHECK(Locate(layout, Register::eRead, 1, 0, false).parameter < 0);   // another space
    // A pixel shader sees what is for every stage and for its own, not the vertex shader's.
    CHECK(At(Locate(layout, Register::eRead, 2, 100, true), 3, 90, true));
    CHECK(Locate(layout, Register::eConstants, 0, 3, true).parameter < 0);
    CHECK(At(Locate(layout, Register::eConstants, 0, 3, false), 4, 0, false));
    CHECK(Visible(D3D12_SHADER_VISIBILITY_ALL, true) && !Visible(D3D12_SHADER_VISIBILITY_VERTEX, true) && Visible(D3D12_SHADER_VISIBILITY_VERTEX, false));

    // A range appended after an unbounded one means nothing: no layout.
    D3D12_DESCRIPTOR_RANGE1 open[2];
    Range(open[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 0, 0);
    Range(open[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);
    D3D12_ROOT_PARAMETER1 openParameter{};
    openParameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    openParameter.DescriptorTable.NumDescriptorRanges = 2;
    openParameter.DescriptorTable.pDescriptorRanges = open;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC openDesc{};
    openDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    openDesc.Desc_1_1.NumParameters = 1;
    openDesc.Desc_1_1.pParameters = &openParameter;
    RootLayout openLayout;
    CHECK(!BuildLayout(openDesc, openLayout));

    // Root signature 1.0.
    D3D12_DESCRIPTOR_RANGE oldRange{};
    oldRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    oldRange.NumDescriptors = 2;
    oldRange.BaseShaderRegister = 5;
    oldRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER oldParameter{};
    oldParameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    oldParameter.DescriptorTable.NumDescriptorRanges = 1;
    oldParameter.DescriptorTable.pDescriptorRanges = &oldRange;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC oldDesc{};
    oldDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    oldDesc.Desc_1_0.NumParameters = 1;
    oldDesc.Desc_1_0.pParameters = &oldParameter;
    RootLayout oldLayout;
    CHECK(BuildLayout(oldDesc, oldLayout));
    CHECK(At(Locate(oldLayout, Register::eRead, 0, 6, false), 0, 1, true));
    CHECK(Locate(oldLayout, Register::eRead, 0, 7, false).parameter < 0);
}
}

int main()
{
    TestFenceWait();
    TestStream();
    TestGroupSizes();
    TestPsv();
    TestTokens();
    TestRdef();
    TestRootLayout();
    if (gFailures)
    {
        std::printf("d3d12 bindings: %d failed\n", gFailures);
        return 1;
    }
    std::printf("d3d12 bindings: all passed\n");
    return 0;
}
