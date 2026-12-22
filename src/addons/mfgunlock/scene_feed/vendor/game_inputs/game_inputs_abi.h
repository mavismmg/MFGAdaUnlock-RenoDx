#pragma once
// Game inputs (V1.8): the public structures of the upscalers and frame generators a game may call, as far as the tap
// (game_inputs.h) reads or answers them. Re-declared here from the vendors' public headers rather than included, as
// xess/d3d12_host.cpp did before: only the members up to the last one used, with their offsets checked.
//   - AMD FidelityFX API (ffx_api.h, ffx_api_types.h, ffx_upscale.h, ffx_framegeneration.h, dx12/ffx_api_dx12.h;
//     FidelityFX SDK 1.1 and later, FSR 3.1 and FSR 4; MIT licence)
//   - AMD FSR 2.1 / 2.2 (ffx_fsr2.h, ffx_types.h of the FSR 2 SDK; MIT licence)
//   - AMD FSR 3.0 (ffx_fsr3.h, ffx_types.h of FidelityFX SDK 1.0; MIT licence)
//   - Intel XeSS Super Resolution (xess_d3d12.h, xess_d3d11.h; XeSS 1.x and 2.x)
// Nothing here is called by the mod's own code: these are the shapes of calls the game makes.
#include <cstddef>
#include <cstdint>

namespace game_inputs::abi
{
// ---------------------------------------------------------------- FidelityFX API (FSR 3.1, FSR 4)
namespace ffx
{
struct Header { uint64_t type; Header* next; };
struct ResourceDescription { uint32_t type, format, width, height, depth, mipCount, flags, usage; };
struct Resource { void* resource; ResourceDescription description; uint32_t state; };
struct Dimensions { uint32_t width, height; };
struct Float2 { float x, y; };
struct Rect { int32_t left, top, width, height; };
static_assert(sizeof(Resource) == 48 && offsetof(Resource, state) == 40);

constexpr uint32_t kOk = 0, kError = 1, kUnknownDescType = 2, kRuntimeError = 3, kNoProvider = 4, kParameter = 6;

// Context creation, configuration, queries and dispatches the tap reads.
constexpr uint64_t kCreateBackendDx12 = 0x00000002u;
constexpr uint64_t kCreateUpscale = 0x00010000u, kDispatchUpscale = 0x00010001u;
constexpr uint64_t kCreateFrameGeneration = 0x00020001u, kConfigureFrameGeneration = 0x00020002u,
    kDispatchFrameGeneration = 0x00020003u, kDispatchFrameGenerationPrepare = 0x00020004u,
    kCallbackFrameGenerationPresent = 0x00020005u, kConfigureFrameGenerationKeyValue = 0x00020006u,
    kQueryFrameGenerationMemory = 0x00020007u, kConfigureFrameGenerationDistortion = 0x00020008u,
    kCreateFrameGenerationHudless = 0x00020009u, kDispatchFrameGenerationPrepareCamera = 0x0002000au;
constexpr uint64_t kCreateSwapChainWrapDx12 = 0x00030001u, kConfigureSwapChainUiDx12 = 0x00030002u,
    kQuerySwapChainCommandListDx12 = 0x00030003u, kQuerySwapChainTextureDx12 = 0x00030004u,
    kCreateSwapChainNewDx12 = 0x00030005u, kCreateSwapChainForHwndDx12 = 0x00030006u,
    kDispatchSwapChainWaitDx12 = 0x00030007u, kConfigureSwapChainKeyValueDx12 = 0x00030008u,
    kQuerySwapChainMemoryDx12 = 0x00030009u;
// ffx_api_vk.h: the frame generation swap chain of a Vulkan game.
constexpr uint64_t kCreateSwapChainVk = 0x00040001u;
constexpr uint64_t kEffectMask = 0xffff0000u, kEffectFrameGeneration = 0x00020000u, kEffectSwapChainDx12 = 0x00030000u;

// FfxApiCreateContextUpscaleFlags and FfxApiCreateContextFramegenerationFlags (the same bits for these).
constexpr uint32_t kHdr = 1u << 0, kDisplayResolutionMv = 1u << 1, kJitteredMv = 1u << 2, kDepthInverted = 1u << 3,
    kDepthInfinite = 1u << 4, kAutoExposure = 1u << 5;
// FfxApiResourceUsage and FfxApiResourceState
constexpr uint32_t kUsageDepth = 1u << 2, kUsageStencil = 1u << 5;
constexpr uint32_t kStateCommon = 1u << 0, kStateUnorderedAccess = 1u << 1, kStateComputeRead = 1u << 2, kStatePixelRead = 1u << 3,
    kStateCopySource = 1u << 4;
constexpr uint32_t kFrameGenerationHdr = 1u << 5;   // FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE
// FfxApiUiCompositionFlags
constexpr uint32_t kUiPremultipliedAlpha = 1u << 0;

struct CreateBackendDx12 { Header header; void* device; };
struct CreateUpscale { Header header; uint32_t flags; Dimensions maxRenderSize, maxUpscaleSize; void* message; };
struct DispatchUpscale
{
    Header header;
    void* commandList;
    Resource color, depth, motionVectors, exposure, reactive, transparencyAndComposition, output;
    Float2 jitterOffset, motionVectorScale;
    Dimensions renderSize, upscaleSize;
    bool enableSharpening;
    float sharpness, frameTimeDelta, preExposure;
    bool reset;
    float cameraNear, cameraFar, cameraFovAngleVertical, viewSpaceToMetersFactor;
    uint32_t flags;
};
static_assert(offsetof(DispatchUpscale, color) == 24 && offsetof(DispatchUpscale, output) == 24 + 6 * 48
    && offsetof(DispatchUpscale, jitterOffset) == 360 && offsetof(DispatchUpscale, renderSize) == 376);

struct CreateFrameGeneration { Header header; uint32_t flags; Dimensions displaySize, maxRenderSize; uint32_t backBufferFormat; };
struct CreateFrameGenerationHudless { Header header; uint32_t hudlessBackBufferFormat; };
using PresentCallback = uint32_t (*)(void* params, void* user);
using GenerationCallback = uint32_t (*)(void* params, void* user);
struct ConfigureFrameGeneration
{
    Header header;
    void* swapChain;
    PresentCallback presentCallback;
    void* presentCallbackUserContext;
    GenerationCallback frameGenerationCallback;
    void* frameGenerationCallbackUserContext;
    bool frameGenerationEnabled;
    bool allowAsyncWorkloads;
    Resource hudlessColor;
    uint32_t flags;
    bool onlyPresentGenerated;
    Rect generationRect;
    uint64_t frameId;
};
static_assert(offsetof(ConfigureFrameGeneration, frameGenerationEnabled) == 56 && offsetof(ConfigureFrameGeneration, hudlessColor) == 64
    && offsetof(ConfigureFrameGeneration, flags) == 112 && offsetof(ConfigureFrameGeneration, frameId) == 136);
struct DispatchFrameGenerationPrepare
{
    Header header;
    uint64_t frameId;
    uint32_t flags;
    void* commandList;
    Dimensions renderSize;
    Float2 jitterOffset, motionVectorScale;
    float frameTimeDelta;
    bool unusedReset;
    float cameraNear, cameraFar, cameraFovAngleVertical, viewSpaceToMetersFactor;
    Resource depth, motionVectors;
};
static_assert(offsetof(DispatchFrameGenerationPrepare, commandList) == 32 && offsetof(DispatchFrameGenerationPrepare, depth) == 88);
struct DispatchFrameGenerationPrepareCamera
{
    Header header;
    float cameraPosition[3], cameraUp[3], cameraRight[3], cameraForward[3];
};
struct CallbackFrameGenerationPresent
{
    Header header;
    void* device;
    void* commandList;
    Resource currentBackBuffer, currentUi, outputSwapChainBuffer;
    bool isGeneratedFrame;
    uint64_t frameId;
};
static_assert(offsetof(CallbackFrameGenerationPresent, currentBackBuffer) == 32 && offsetof(CallbackFrameGenerationPresent, frameId) == 184);
struct CreateSwapChainWrapDx12 { Header header; void** swapChain; void* gameQueue; };
struct CreateSwapChainNewDx12 { Header header; void** swapChain; void* desc; void* dxgiFactory; void* gameQueue; };
struct CreateSwapChainForHwndDx12
{
    Header header;
    void** swapChain;
    void* hwnd;
    void* desc;              // DXGI_SWAP_CHAIN_DESC1*
    void* fullscreenDesc;    // DXGI_SWAP_CHAIN_FULLSCREEN_DESC*
    void* dxgiFactory;
    void* gameQueue;
};
struct ConfigureSwapChainUiDx12 { Header header; Resource uiResource; uint32_t flags; };
struct QuerySwapChainCommandListDx12 { Header header; void** commandList; };
struct QuerySwapChainTextureDx12 { Header header; Resource* texture; };
struct MemoryUsage { uint64_t totalUsageInBytes, aliasableUsageInBytes; };
struct QueryMemory { Header header; MemoryUsage* usage; };

using CreateFn = uint32_t (*)(void** context, Header* desc, const void* allocation);
using DestroyFn = uint32_t (*)(void** context, const void* allocation);
using ConfigureFn = uint32_t (*)(void** context, const Header* desc);
using QueryFn = uint32_t (*)(void** context, Header* desc);
using DispatchFn = uint32_t (*)(void** context, const Header* desc);
}

// ---------------------------------------------------------------- FSR 2.1 / 2.2 (ffx_fsr2_api_x64.dll)
namespace fsr2
{
struct ResourceDescription { uint32_t type, format, width, height, depth, mipCount, flags; };
struct Resource
{
    void* resource;
    wchar_t name[64];
    ResourceDescription description;
    uint32_t state;
    bool isDepth;
    uint64_t descriptorData;
};
static_assert(offsetof(Resource, description) == 136 && offsetof(Resource, state) == 164 && sizeof(Resource) == 184);
struct Dimensions { uint32_t width, height; };
struct Float2 { float x, y; };
struct DispatchDescription
{
    void* commandList;
    Resource color, depth, motionVectors, exposure, reactive, transparencyAndComposition, output;
    Float2 jitterOffset, motionVectorScale;
    Dimensions renderSize;
    bool enableSharpening;
    float sharpness, frameTimeDelta, preExposure;
    bool reset;
    float cameraNear, cameraFar, cameraFovAngleVertical;
};
static_assert(offsetof(DispatchDescription, jitterOffset) == 8 + 7 * 184);
// FfxFsr2ContextDescription begins with its flags, then the maximum render size and the display size.
struct ContextDescriptionHead { uint32_t flags; Dimensions maxRenderSize, displaySize; };
// FfxResourceStates of FSR 2.
constexpr uint32_t kUnorderedAccess = 1u << 0, kComputeRead = 1u << 1, kCopySource = 1u << 2, kCopyDest = 1u << 3;
using CreateFn = int32_t (*)(void* context, const ContextDescriptionHead* description);
using DispatchFn = int32_t (*)(void* context, const DispatchDescription* description);
using DestroyFn = int32_t (*)(void* context);
}

// ---------------------------------------------------------------- FSR 3.0 (ffx_fsr3_x64.dll, FidelityFX SDK 1.0)
namespace fsr3
{
struct ResourceDescription { uint32_t type, format, width, height, depth, mipCount, flags, usage; };
struct Resource
{
    void* resource;
    ResourceDescription description;
    uint32_t state;
    wchar_t name[64];
};
static_assert(offsetof(Resource, state) == 40 && sizeof(Resource) == 176);
struct Dimensions { uint32_t width, height; };
struct Float2 { float x, y; };
struct DispatchUpscaleDescription
{
    void* commandList;
    Resource color, depth, motionVectors, exposure, reactive, transparencyAndComposition, upscaleOutput;
    Float2 jitterOffset, motionVectorScale;
    Dimensions renderSize;
    bool enableSharpening;
    float sharpness, frameTimeDelta, preExposure;
    bool reset;
    float cameraNear, cameraFar, cameraFovAngleVertical;
};
static_assert(offsetof(DispatchUpscaleDescription, jitterOffset) == 8 + 7 * 176);
// FfxFsr3ContextDescription begins with its flags, then the maximum render size, the upscale output size and the
// display size.
struct ContextDescriptionHead { uint32_t flags; Dimensions maxRenderSize, upscaleOutputSize, displaySize; };
using CreateFn = int32_t (*)(void* context, ContextDescriptionHead* description);
using DispatchUpscaleFn = int32_t (*)(void* context, const DispatchUpscaleDescription* description);
using DestroyFn = int32_t (*)(void* context);
}

// ---------------------------------------------------------------- XeSS Super Resolution (libxess.dll, libxess_dx11.dll)
namespace xess
{
struct Coord { uint32_t x, y; };
struct ExecuteParams   // xess_d3d12_execute_params_t and xess_d3d11_execute_params_t (the D3D11 one ends at outputColorBase)
{
    void* color;
    void* velocity;
    void* depth;
    void* exposureScale;
    void* responsiveMask;
    void* output;
    float jitterOffsetX, jitterOffsetY;
    float exposureScaleValue;
    uint32_t resetHistory;
    uint32_t inputWidth, inputHeight;
    Coord inputColorBase, inputMotionVectorBase, inputDepthBase, inputResponsiveMaskBase, reserved0, outputColorBase;
};
static_assert(offsetof(ExecuteParams, inputColorBase) == 72 && offsetof(ExecuteParams, outputColorBase) == 112);
// xess_vk_image_view_info and xess_vk_execute_params_t (xess_vk.h, XeSS 2.0 and later; packed to 8).
struct VkView
{
    uint64_t view, image;
    uint32_t aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount;   // VkImageSubresourceRange
    int32_t format;
    uint32_t width, height;
};
static_assert(sizeof(VkView) == 48 && offsetof(VkView, format) == 36);
struct VkExecuteParams
{
    VkView color, velocity, depth, exposureScale, responsiveMask, output;
    float jitterOffsetX, jitterOffsetY;
    float exposureScaleValue;
    uint32_t resetHistory;
    uint32_t inputWidth, inputHeight;
    Coord inputColorBase, inputMotionVectorBase, inputDepthBase, inputResponsiveMaskBase, reserved0, outputColorBase;
};
static_assert(offsetof(VkExecuteParams, jitterOffsetX) == 288 && offsetof(VkExecuteParams, inputWidth) == 304
    && offsetof(VkExecuteParams, outputColorBase) == 352);
// The start of xess_d3d12_init_params_t, xess_d3d11_init_params_t and xess_vk_init_params_t alike.
struct InitParams { Coord outputResolution; int32_t qualitySetting; uint32_t initFlags; };
// xess_init_flags_t
constexpr uint32_t kHighResMv = 1u << 0, kInvertedDepth = 1u << 1, kExposureTexture = 1u << 2, kResponsiveMask = 1u << 3,
    kNdcVelocity = 1u << 4, kJitteredMv = 1u << 5, kLdrInputColor = 1u << 6;
struct Version { uint16_t major, minor, patch, reserved; };
using D3D12ExecuteFn = int32_t (*)(void* context, void* list, const ExecuteParams* params);
using D3D11ExecuteFn = int32_t (*)(void* context, const ExecuteParams* params);
using VkExecuteFn = int32_t (*)(void* context, void* commandBuffer, const VkExecuteParams* params);
using GetInitParamsFn = int32_t (*)(void* context, void* params);
using GetScaleFn = int32_t (*)(void* context, float* x, float* y);
using GetVersionFn = int32_t (*)(Version* version);
}
}
