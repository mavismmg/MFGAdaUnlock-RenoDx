#pragma once
// dlss11input.1: what a DirectX 11 game hands its own DLSS Super Resolution, read from the call's parameters (NGX's own
// names) into the shape XeSS on DirectX 11 has (Call11). Reading only: nothing is written to the parameters or the textures.
#include "game_inputs/game_inputs.h"
#include <d3d11.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

namespace game_inputs::dlss11
{
// The texture under `key`: ID3D11Resource*, or void* as some engines store it. A block may name one of an earlier call.
inline ID3D11Resource* Named(const NVSDK_NGX_Parameter* parameters, const char* key) noexcept
{
    __try {
        ID3D11Resource* value = nullptr;
        void* raw = nullptr;
        if (NVSDK_NGX_SUCCEED(parameters->Get(key, &value)) && value) return value;
        if (NVSDK_NGX_SUCCEED(parameters->Get(key, &raw)) && raw) return static_cast<ID3D11Resource*>(raw);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}
inline bool Describe(ID3D11Resource* resource, D3D11_TEXTURE2D_DESC& desc) noexcept
{
    __try {
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dimension);
        if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
        static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
        return desc.Width != 0 && desc.Height != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
inline uint32_t Number(const NVSDK_NGX_Parameter* parameters, const char* key) noexcept
{
    unsigned int value = 0;
    return NVSDK_NGX_SUCCEED(parameters->Get(key, &value)) ? value : 0u;
}

// False: no upscaling call (no picture or no output under DLSS's names). True: the game's DLSS runs, and call.inputs says
// whether its depth and vectors can be taken; where they can't, call.why does.
inline bool Read(const NVSDK_NGX_Parameter* parameters, Call11& call) noexcept
{
    call = Call11{};
    call.runtime = Runtime::eDlss;
    call.inputs = false;
    if (!parameters) return false;
    call.color = Named(parameters, NVSDK_NGX_Parameter_Color);
    call.output = Named(parameters, NVSDK_NGX_Parameter_Output);
    if (!call.color || !call.output) return false;
    call.depth = Named(parameters, NVSDK_NGX_Parameter_Depth);
    call.motion = Named(parameters, NVSDK_NGX_Parameter_MotionVectors);
    const auto refuse = [&](const char* why) { call.why = why; return true; };
    if (!call.depth) return refuse("no_depth");
    if (!call.motion) return refuse("no_vectors");
    D3D11_TEXTURE2D_DESC depth{}, motion{}, output{};
    if (!Describe(call.depth, depth) || !Describe(call.motion, motion) || !Describe(call.output, output)) return refuse("no_texture");
    call.depthFormat = uint32_t(depth.Format);
    call.motionFormat = uint32_t(motion.Format);
    // Parts that do not start at the origin are not taken (the observer copies whole textures).
    for (const char* const key : {NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y,
            NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y,
            NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y,
            NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y})
        if (Number(parameters, key)) return refuse("subrect");
    // The rendered size: the part the game passes, else the feature's, else the depth's.
    call.renderWidth = Number(parameters, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
    call.renderHeight = Number(parameters, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
    if (!call.renderWidth || !call.renderHeight) {
        call.renderWidth = Number(parameters, NVSDK_NGX_Parameter_Width);
        call.renderHeight = Number(parameters, NVSDK_NGX_Parameter_Height);
    }
    if (!call.renderWidth || !call.renderHeight) { call.renderWidth = depth.Width; call.renderHeight = depth.Height; }
    call.outputWidth = Number(parameters, NVSDK_NGX_Parameter_OutWidth);
    call.outputHeight = Number(parameters, NVSDK_NGX_Parameter_OutHeight);
    if (!call.outputWidth || !call.outputHeight) { call.outputWidth = output.Width; call.outputHeight = output.Height; }
    // Where the block does not carry the feature's flags, the vectors' own size says which they are.
    bool displayMotion = motion.Width == call.outputWidth && motion.Height == call.outputHeight
        && (motion.Width != call.renderWidth || motion.Height != call.renderHeight);
    int flags = 0;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags))) {
        call.flagsKnown = true;
        call.inverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
        call.hdr = (flags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0;
        displayMotion = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) == 0;
    }
    call.motionWidth = displayMotion ? call.outputWidth : call.renderWidth;
    call.motionHeight = displayMotion ? call.outputHeight : call.renderHeight;
    float number = 0.0f;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &number)) && number != 0.0f) call.motionScaleX = number;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &number)) && number != 0.0f) call.motionScaleY = number;
    if (!UsableScale(call.motionScaleX, call.motionScaleY)) return refuse("scale");
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &number))) call.jitterX = number;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &number))) call.jitterY = number;
    int reset = 0;
    if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Reset, &reset))) call.reset = reset != 0;
    call.inputs = true;
    return true;
}
}
