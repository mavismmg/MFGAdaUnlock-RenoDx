#pragma once
// What a game hands DLSS Super Resolution (or Ray Reconstruction) on Vulkan, read from the call's parameter map (NGX's
// own names). Shared by the XeMFG Vulkan host (vk_host.cpp) and the scene feed (scene_feed/vulkan_game_inputs.cpp).
#include "xess/vulkan/vk_host.h"
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_params.h>
#include <algorithm>

namespace xess_vulkan
{
// False: not an upscaling call with depth and motion vectors as image views.
inline bool ReadDlssParameters(const NVSDK_NGX_Parameter* parameters, DlssInputs& in)
{
    if (!parameters) return false;
    void* depthValue = nullptr;
    void* motionValue = nullptr;
    if (NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_Depth, &depthValue)) || !depthValue ||
        NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_MotionVectors, &motionValue)) || !motionValue)
        return false;
    const auto* depth = static_cast<const NVSDK_NGX_Resource_VK*>(depthValue);
    const auto* motion = static_cast<const NVSDK_NGX_Resource_VK*>(motionValue);
    if (depth->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || motion->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW) return false;
    in = DlssInputs{};
    in.depth = depth->Resource.ImageViewInfo.Image;
    in.depthView = depth->Resource.ImageViewInfo.ImageView;
    in.depthFormat = depth->Resource.ImageViewInfo.Format;
    in.motion = motion->Resource.ImageViewInfo.Image;
    in.motionView = motion->Resource.ImageViewInfo.ImageView;
    in.motionFormat = motion->Resource.ImageViewInfo.Format;
    if (depth->Resource.ImageViewInfo.SubresourceRange.aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT &&
        depth->Resource.ImageViewInfo.SubresourceRange.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT)
        return false;
    unsigned int value = 0;
    int flags = 0;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags))) {
        in.flagsKnown = true;
        in.depthInverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
        in.motionJittered = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) != 0;
        in.motionLowRes = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
    }
    // The rendered area: the subrect when the game passes one, else the feature's render size, else the depth.
    uint32_t width = 0, height = 0;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &value))) width = value;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &value))) height = value;
    if (!width || !height) {
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Width, &value))) width = value;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Height, &value))) height = value;
    }
    if (!width || !height) {
        width = depth->Resource.ImageViewInfo.Width;
        height = depth->Resource.ImageViewInfo.Height;
    }
    in.renderWidth = std::min(width, depth->Resource.ImageViewInfo.Width);
    in.renderHeight = std::min(height, depth->Resource.ImageViewInfo.Height);
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_OutWidth, &value))) in.outputWidth = value;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_OutHeight, &value))) in.outputHeight = value;
    if (in.motionLowRes || !in.outputWidth || !in.outputHeight) {
        in.motionWidth = std::min(in.renderWidth, motion->Resource.ImageViewInfo.Width);
        in.motionHeight = std::min(in.renderHeight, motion->Resource.ImageViewInfo.Height);
    } else {
        in.motionWidth = std::min(in.outputWidth, motion->Resource.ImageViewInfo.Width);
        in.motionHeight = std::min(in.outputHeight, motion->Resource.ImageViewInfo.Height);
    }
    float number = 0;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &number))) in.jitterX = number;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &number))) in.jitterY = number;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &number)) && number != 0) in.motionScaleX = number;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &number)) && number != 0) in.motionScaleY = number;
    int reset = 0;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Reset, &reset))) in.reset = reset != 0;
    return true;
}
}
