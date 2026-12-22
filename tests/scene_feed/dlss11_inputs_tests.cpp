// dlss11input.1: what a DirectX 11 game's own DLSS call is read as (game_inputs/dlss11.h), on a parameter map of the test's
// own and WARP textures. No provider DLL and no graphics card.
#include "game_inputs/dlss11.h"
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <string>

namespace
{
using Microsoft::WRL::ComPtr;
int gFailures = 0;
void Check(bool passed, const char* what)
{
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", what);
    if (!passed) ++gFailures;
}

struct Map final : NVSDK_NGX_Parameter
{
    std::map<std::string, double> numbers;
    std::map<std::string, ID3D11Resource*> textures;
    std::map<std::string, void*> pointers;
    template<class T> NVSDK_NGX_Result Number(const char* name, T* out) const
    {
        const auto found = numbers.find(name);
        if (found == numbers.end()) return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
        *out = T(found->second);
        return NVSDK_NGX_Result_Success;
    }
    template<class M, class T> static NVSDK_NGX_Result Find(const M& map, const char* name, T** out)
    {
        const auto found = map.find(name);
        if (found == map.end()) return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
        *out = found->second;
        return NVSDK_NGX_Result_Success;
    }
    void Set(const char* name, unsigned long long value) override { numbers[name] = double(value); }
    void Set(const char* name, float value) override { numbers[name] = value; }
    void Set(const char* name, double value) override { numbers[name] = value; }
    void Set(const char* name, unsigned int value) override { numbers[name] = value; }
    void Set(const char* name, int value) override { numbers[name] = value; }
    void Set(const char* name, ID3D11Resource* value) override { textures[name] = value; }
    void Set(const char*, ID3D12Resource*) override {}
    void Set(const char* name, void* value) override { pointers[name] = value; }
    NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, float* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, double* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, unsigned int* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, int* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, ID3D11Resource** out) const override { return Find(textures, name, out); }
    NVSDK_NGX_Result Get(const char*, ID3D12Resource**) const override { return NVSDK_NGX_Result_FAIL_UnsupportedParameter; }
    NVSDK_NGX_Result Get(const char* name, void** out) const override { return Find(pointers, name, out); }
    void Reset() override { numbers.clear(); textures.clear(); pointers.clear(); }
};

ComPtr<ID3D11Texture2D> Texture(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT format, UINT bind)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = bind;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture))) texture.Reset();
    return texture;
}
bool Refused(const Map& map, const char* why)
{
    game_inputs::Call11 call;
    const bool upscales = game_inputs::dlss11::Read(&map, call);
    std::printf("refused: %s\n", call.why);
    return upscales && !call.inputs && !std::strcmp(call.why, why) && call.runtime == game_inputs::Runtime::eDlss;
}
}

int main()
{
    using game_inputs::Call11;
    using game_inputs::Runtime;
    using game_inputs::dlss11::Read;
    ComPtr<ID3D11Device> device;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr))) {
        std::printf("FAILED: no WARP device\n");
        return 1;
    }
    constexpr UINT kSrv = D3D11_BIND_SHADER_RESOURCE;
    const auto color = Texture(device.Get(), 1280, 720, DXGI_FORMAT_R16G16B16A16_FLOAT, kSrv);
    const auto depth = Texture(device.Get(), 1280, 720, DXGI_FORMAT_R24G8_TYPELESS, kSrv | D3D11_BIND_DEPTH_STENCIL);
    const auto motion = Texture(device.Get(), 1280, 720, DXGI_FORMAT_R16G16_FLOAT, kSrv);
    const auto wideMotion = Texture(device.Get(), 1920, 1080, DXGI_FORMAT_R16G16_FLOAT, kSrv);
    const auto output = Texture(device.Get(), 1920, 1080, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
    ComPtr<ID3D11Buffer> buffer;
    const D3D11_BUFFER_DESC bufferDesc{256, D3D11_USAGE_DEFAULT, kSrv, 0, 0, 0};
    if (!color || !depth || !motion || !wideMotion || !output || FAILED(device->CreateBuffer(&bufferDesc, nullptr, &buffer))) {
        std::printf("FAILED: textures\n");
        return 1;
    }

    Map map;
    Call11 call;
    Check(!Read(nullptr, call) && !Read(&map, call), "an empty block is no upscaling call");
    map.textures[NVSDK_NGX_Parameter_Depth] = depth.Get();
    map.textures[NVSDK_NGX_Parameter_MotionVectors] = motion.Get();
    Check(!Read(&map, call), "nor is one without DLSS's picture and output (frame generation has a depth and vectors too)");
    map.textures[NVSDK_NGX_Parameter_Color] = color.Get();
    map.textures[NVSDK_NGX_Parameter_Output] = output.Get();
    Check(Read(&map, call) && call.inputs && call.runtime == Runtime::eDlss && call.renderWidth == 1280 && call.renderHeight == 720
        && call.motionWidth == 1280 && call.outputWidth == 1920 && call.outputHeight == 1080 && !call.flagsKnown
        && call.motionScaleX == 1.0f && call.motionScaleY == 1.0f && call.depth == depth.Get() && call.motion == motion.Get(),
        "with nothing else said the textures' own sizes and a scale of 1 stand");

    // The numbers of a game at Quality: vectors in screens (scale = the render size), depth reversed.
    map.numbers[NVSDK_NGX_Parameter_Width] = 1280;
    map.numbers[NVSDK_NGX_Parameter_Height] = 720;
    map.numbers[NVSDK_NGX_Parameter_OutWidth] = 1920;
    map.numbers[NVSDK_NGX_Parameter_OutHeight] = 1080;
    map.numbers[NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags] = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted
        | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    map.numbers[NVSDK_NGX_Parameter_MV_Scale_X] = -1280.0;
    map.numbers[NVSDK_NGX_Parameter_MV_Scale_Y] = 720.0;
    map.numbers[NVSDK_NGX_Parameter_Jitter_Offset_X] = 0.25;
    map.numbers[NVSDK_NGX_Parameter_Jitter_Offset_Y] = -0.375;
    map.numbers[NVSDK_NGX_Parameter_Reset] = 1;
    Check(Read(&map, call) && call.inputs && call.flagsKnown && call.inverted && call.hdr && call.motionScaleX == -1280.0f
        && call.motionScaleY == 720.0f && call.jitterX == 0.25f && call.jitterY == -0.375f && call.reset
        && call.depthFormat == uint32_t(DXGI_FORMAT_R24G8_TYPELESS) && call.motionFormat == uint32_t(DXGI_FORMAT_R16G16_FLOAT),
        "flags, scale, jitter and reset are the call's");
    map.numbers[NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width] = 960;
    map.numbers[NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height] = 540;
    Check(Read(&map, call) && call.renderWidth == 960 && call.renderHeight == 540 && call.motionWidth == 960 && call.motionHeight == 540,
        "a dynamic resolution's part is the size of both");
    map.numbers.erase(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
    map.numbers.erase(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);

    // Vectors at the output's size: by the flags, and by their own size where the block has no flags.
    map.textures[NVSDK_NGX_Parameter_MotionVectors] = wideMotion.Get();
    map.numbers[NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags] = 0;
    Check(Read(&map, call) && call.motionWidth == 1920 && call.motionHeight == 1080 && !call.inverted && call.renderWidth == 1280,
        "display-size vectors keep their own size");
    map.numbers.erase(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags);
    Check(Read(&map, call) && !call.flagsKnown && call.motionWidth == 1920 && call.motionHeight == 1080, "and are told by it without flags");
    map.textures[NVSDK_NGX_Parameter_MotionVectors] = motion.Get();

    // As some engines store them.
    map.pointers[NVSDK_NGX_Parameter_Depth] = static_cast<ID3D11Resource*>(depth.Get());
    map.textures.erase(NVSDK_NGX_Parameter_Depth);
    Check(Read(&map, call) && call.inputs && call.depth == depth.Get(), "a texture stored as void* is read");
    map.pointers.clear();

    // What is not taken. The game's DLSS runs all the same, and Read says so.
    Check(Refused(map, "no_depth"), "no depth");
    map.textures[NVSDK_NGX_Parameter_Depth] = buffer.Get();
    Check(Refused(map, "no_texture"), "a depth that is no texture");
    map.textures[NVSDK_NGX_Parameter_Depth] = depth.Get();
    map.textures.erase(NVSDK_NGX_Parameter_MotionVectors);
    Check(Refused(map, "no_vectors"), "no vectors");
    map.textures[NVSDK_NGX_Parameter_MotionVectors] = motion.Get();
    map.numbers[NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X] = 8;
    Check(Refused(map, "subrect"), "a part that does not start at the origin");
    map.numbers.erase(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);
    map.numbers[NVSDK_NGX_Parameter_MV_Scale_X] = std::numeric_limits<double>::infinity();
    Check(Refused(map, "scale"), "a scale that is no number");
    map.numbers[NVSDK_NGX_Parameter_MV_Scale_X] = 0.0;
    Check(Read(&map, call) && call.inputs && call.motionScaleX == 1.0f, "a scale of 0 is one that was not given");
    // XeSS on DirectX 11 keeps what it had.
    Check(Call11{}.runtime == Runtime::eXess11 && Call11{}.inputs, "a call that names no runtime is XeSS's");
    std::printf("%s: %d failure(s)\n", gFailures ? "FAILED" : "PASSED", gFailures);
    return gFailures ? 1 : 0;
}
