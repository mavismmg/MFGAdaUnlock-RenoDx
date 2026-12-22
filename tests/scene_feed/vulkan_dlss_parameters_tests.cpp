// V1.8.1: what a Vulkan game's DLSS call is read as (xess/vulkan/dlss_vk_parameters.h), on a parameter map of the test's own.
// No provider DLL, Vulkan device or graphics card.
#include "xess/vulkan/dlss_vk_parameters.h"
#include <cstdio>
#include <map>
#include <string>

struct ID3D11Resource;
struct ID3D12Resource;

namespace
{
int gFailures = 0;
void Check(bool passed, const char* what)
{
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", what);
    if (!passed) ++gFailures;
}

struct Map final : NVSDK_NGX_Parameter
{
    std::map<std::string, double> numbers;
    std::map<std::string, void*> pointers;
    template<class T> NVSDK_NGX_Result Number(const char* name, T* out) const
    {
        const auto found = numbers.find(name);
        if (found == numbers.end()) return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
        *out = T(found->second);
        return NVSDK_NGX_Result_Success;
    }
    template<class T> NVSDK_NGX_Result Pointer(const char* name, T** out) const
    {
        const auto found = pointers.find(name);
        if (found == pointers.end()) return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
        *out = static_cast<T*>(found->second);
        return NVSDK_NGX_Result_Success;
    }
    void Set(const char* name, unsigned long long value) override { numbers[name] = double(value); }
    void Set(const char* name, float value) override { numbers[name] = value; }
    void Set(const char* name, double value) override { numbers[name] = value; }
    void Set(const char* name, unsigned int value) override { numbers[name] = value; }
    void Set(const char* name, int value) override { numbers[name] = value; }
    void Set(const char*, ID3D11Resource*) override {}
    void Set(const char*, ID3D12Resource*) override {}
    void Set(const char* name, void* value) override { pointers[name] = value; }
    NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, float* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, double* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, unsigned int* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char* name, int* out) const override { return Number(name, out); }
    NVSDK_NGX_Result Get(const char*, ID3D11Resource**) const override { return NVSDK_NGX_Result_FAIL_UnsupportedParameter; }
    NVSDK_NGX_Result Get(const char*, ID3D12Resource**) const override { return NVSDK_NGX_Result_FAIL_UnsupportedParameter; }
    NVSDK_NGX_Result Get(const char* name, void** out) const override { return Pointer(name, out); }
    void Reset() override { numbers.clear(); pointers.clear(); }
};

NVSDK_NGX_Resource_VK View(uintptr_t id, VkFormat format, VkImageAspectFlags aspect, uint32_t width, uint32_t height)
{
    NVSDK_NGX_Resource_VK resource{};
    resource.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    auto& view = resource.Resource.ImageViewInfo;
    view.Image = reinterpret_cast<VkImage>(id);
    view.ImageView = reinterpret_cast<VkImageView>(id + 1);
    view.Format = format;
    view.SubresourceRange = {aspect, 0, 1, 0, 1};
    view.Width = width;
    view.Height = height;
    return resource;
}
}

int main()
{
    NVSDK_NGX_Resource_VK depth = View(0x1000, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT, 2560, 1440);
    NVSDK_NGX_Resource_VK motion = View(0x2000, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 2560, 1440);
    Map map;
    xess_vulkan::DlssInputs in;
    Check(!xess_vulkan::ReadDlssParameters(nullptr, in) && !xess_vulkan::ReadDlssParameters(&map, in), "a call without depth and vectors is not read");
    map.pointers[NVSDK_NGX_Parameter_Depth] = &depth;
    Check(!xess_vulkan::ReadDlssParameters(&map, in), "nor one without vectors");
    map.pointers[NVSDK_NGX_Parameter_MotionVectors] = &motion;

    Check(xess_vulkan::ReadDlssParameters(&map, in) && in.renderWidth == 2560 && in.renderHeight == 1440 && in.motionWidth == 2560 && !in.flagsKnown
        && in.motionScaleX == 1.0f && in.motionScaleY == 1.0f && in.depthLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        && in.depthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT, "with nothing else said the images' own size and a scale of 1 stand");

    map.numbers[NVSDK_NGX_Parameter_Width] = 2560;
    map.numbers[NVSDK_NGX_Parameter_Height] = 1440;
    map.numbers[NVSDK_NGX_Parameter_OutWidth] = 3840;
    map.numbers[NVSDK_NGX_Parameter_OutHeight] = 2160;
    map.numbers[NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width] = 1920;
    map.numbers[NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height] = 1080;
    map.numbers[NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags] = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    map.numbers[NVSDK_NGX_Parameter_Jitter_Offset_X] = 0.25;
    map.numbers[NVSDK_NGX_Parameter_Jitter_Offset_Y] = -0.375;
    map.numbers[NVSDK_NGX_Parameter_MV_Scale_X] = -1920.0;
    map.numbers[NVSDK_NGX_Parameter_MV_Scale_Y] = 1080.0;
    map.numbers[NVSDK_NGX_Parameter_Reset] = 1;
    Check(xess_vulkan::ReadDlssParameters(&map, in) && in.renderWidth == 1920 && in.renderHeight == 1080 && in.motionWidth == 1920 && in.motionHeight == 1080
        && in.outputWidth == 3840 && in.outputHeight == 2160, "a dynamic resolution's part is the size of both");
    Check(in.flagsKnown && in.depthInverted && in.motionLowRes && !in.motionJittered && in.jitterX == 0.25f && in.jitterY == -0.375f
        && in.motionScaleX == -1920.0f && in.motionScaleY == 1080.0f && in.reset, "flags, jitter, scale and reset are the call's");

    motion = View(0x2000, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 3840, 2160);
    map.numbers[NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags] = NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    map.numbers.erase(NVSDK_NGX_Parameter_Reset);
    Check(xess_vulkan::ReadDlssParameters(&map, in) && !in.motionLowRes && in.motionWidth == 3840 && in.motionHeight == 2160 && in.renderWidth == 1920
        && in.motionJittered && !in.depthInverted && !in.reset, "display-size vectors keep their own size");
    map.numbers[NVSDK_NGX_Parameter_MV_Scale_X] = 0.0;
    Check(xess_vulkan::ReadDlssParameters(&map, in) && in.motionScaleX == 1.0f, "a scale of 0 is one that was not given");
    depth.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER;
    Check(!xess_vulkan::ReadDlssParameters(&map, in), "a depth that is not an image view is not read");
    std::printf("%s: %d failure(s)\n", gFailures ? "FAILED" : "PASSED", gFailures);
    return gFailures ? 1 : 0;
}
