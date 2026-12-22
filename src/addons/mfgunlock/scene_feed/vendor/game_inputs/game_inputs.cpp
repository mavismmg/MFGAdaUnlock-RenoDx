// Game inputs (V1.8): the tap's hooks on the game's upscalers, and its discovery (game_inputs.h).
//
// Every hook reads the call into a Call, hands it to the XeMFG host's observer and then to the feed's handler, and
// calls the game's runtime unless the feed answered that DLSS wrote the call's output. A call that cannot be read
// (an unknown layout, a resource that is no DirectX 12 texture, a size that does not fit its texture) goes to the
// runtime untouched and is counted as refused. Calls made from inside another of the tap's hooks (a FidelityFX loader
// calling into the provider module) pass straight through.
#include "../../feed_host.hpp"
#include "game_inputs/game_inputs_internal.h"
#include "game_inputs/game_inputs_vk.h"
#include "game_inputs/dlss11.h"
#include "optiscaler_host.h"
#include "overlay_native.h"
#include "single_module.h"
#include "xess/module_list.h"
#include <MinHook.h>
#include <Psapi.h>
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace game_inputs
{
using Microsoft::WRL::ComPtr;

namespace
{
std::atomic<CallHandler> gFeed{nullptr};
std::atomic<Wanted> gFeedWanted{nullptr};
std::atomic<CallObserver> gXemfg{nullptr};
std::atomic<Wanted> gXemfgWanted{nullptr};
std::atomic<FgSwitched> gFgSwitched{nullptr};
std::atomic<Call11Handler> gFeed11{nullptr};
std::atomic<CallVkHandler> gFeedVk{nullptr};

std::atomic<uint64_t> gCalls[kRuntimes]{};
std::atomic<uint64_t> gReplaced{0}, gRefused{0};
std::atomic<uint32_t> gLast{0}, gHookedModules{0};

thread_local int tInside = 0;
thread_local int tFrameGenerationCreate = 0;
thread_local int tTakingOver = 0;

std::mutex gHookMutex;              // gHooked and the module tables below
std::unordered_set<void*> gHooked;
std::mutex gDiscoveryMutex;

bool Asked(const std::atomic<Wanted>& wanted) noexcept
{
    const Wanted function = wanted.load(std::memory_order_acquire);
    return function && function();
}

std::wstring BaseName(HMODULE module)
{
    wchar_t name[MAX_PATH]{};
    return GetModuleBaseNameW(GetCurrentProcess(), module, name, MAX_PATH) ? std::wstring(name) : std::wstring();
}
std::wstring Lower(std::wstring text)
{
    for (auto& c : text) c = wchar_t(towlower(c));
    return text;
}
bool StartsWith(const std::wstring& text, const wchar_t* prefix)
{
    return text.rfind(prefix, 0) == 0;
}
// Modules of the mod's own folders, and OptiScaler's, are never the game's.
bool OwnFolder(HMODULE module) noexcept
{
    try {
        wchar_t path[2048]{};
        const DWORD length = GetModuleFileNameW(module, path, DWORD(std::size(path)));
        if (!length || length >= std::size(path)) return true;
        const std::wstring lower = Lower(std::wstring(path, length));
        // MFG Unlock: our Streamline folder, and Intel's frame generation while XeMFG is what loads it.
        if (lower.find(L"\\mfgunlock-") != std::wstring::npos) return true;
        if (lower.find(L"libxess_fg") != std::wstring::npos && mfgunlock::scenefeed::callbacks().xefg_is_ours
            && mfgunlock::scenefeed::callbacks().xefg_is_ours()) return true;
        return lower.find(L"\\rtxmfg-") != std::wstring::npos || lower.find(L"\\xessmfg\\") != std::wstring::npos
            || lower.find(L"\\optiscaler\\") != std::wstring::npos;
    } catch (...) { return true; }
}

// Whether Streamline makes the NGX call this thread is in: a frame on its stack (past the mod's own) is in a module of
// Streamline's (its plugins export slGetPluginFunction, its interposer slEvaluateFeature). The feed never takes a game
// that runs Streamline itself, so in a feed game that Streamline is the seat's own: its DLSS, and its frame generation,
// which evaluates on Streamline's own worker thread (nv.sl.dlss_g.thread.dlssg) with the one NGX parameter block
// Streamline keeps for every feature, so the DLSS inputs set for the last upscale are still named there.
bool FromStreamline() noexcept
{
    void* frames[24]{};
    const USHORT count = RtlCaptureStackBackTrace(1, USHORT(std::size(frames)), frames, nullptr);
    const HMODULE self = single_module::Self();
    HMODULE last = nullptr;
    for (USHORT i = 0; i < count; ++i) {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(frames[i]), &module) || !module || module == self || module == last)
            continue;
        last = module;
        if (GetProcAddress(module, "slGetPluginFunction") || GetProcAddress(module, "slEvaluateFeature")) return true;
    }
    return false;
}

// The part of a texture a call reads, from (x, y): false when it is no 2D texture or the part does not fit it.
bool Part(ID3D12Resource* resource, uint32_t state, uint32_t x, uint32_t y, uint32_t width, uint32_t height, Image12& out) noexcept
{
    if (!resource) return false;
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !FitsTexture(x + width, y + height, desc.Width, desc.Height))
        return false;
    out.resource = resource;
    out.state = state;
    out.x = x;
    out.y = y;
    out.width = width;
    out.height = height;
    return true;
}
// A whole texture (its size from its description).
bool Whole(ID3D12Resource* resource, uint32_t state, Image12& out) noexcept
{
    if (!resource) return false;
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !desc.Width || !desc.Height) return false;
    return Part(resource, state, 0, 0, uint32_t(desc.Width), desc.Height, out);
}

Answer Deliver(const Call& call) noexcept
{
    internal::Count(call.runtime);
    if (!FrameGeneration(call.runtime) && call.runtime != Runtime::eDlss)
        if (const CallObserver observer = gXemfg.load(std::memory_order_acquire)) observer(call);
    Answer answer = Answer::eNotTaken;
    if (const CallHandler handler = gFeed.load(std::memory_order_acquire)) answer = handler(call);
    if (answer == Answer::eReplaced) gReplaced.fetch_add(1, std::memory_order_relaxed);
    return answer;
}

// Hook events (game_inputs.h SetHookObserver): kept for an observer that subscribes later, and passed to the one there.
std::mutex gEventMutex;
std::vector<HookEvent> gEvents;
HookObserver gHookObserver = nullptr;   // under gEventMutex

void Report(Runtime runtime, HMODULE module, bool complete, bool refused, const abi::xess::Version* version = nullptr) noexcept
{
    HookEvent event;
    event.runtime = runtime;
    event.complete = complete;
    event.refused = refused;
    if (version) {
        event.major = version->major;
        event.minor = version->minor;
        event.patch = version->patch;
    }
    HookObserver observer = nullptr;
    try {
        const std::wstring name = BaseName(module);
        wcsncpy_s(event.module, name.c_str(), _TRUNCATE);
        std::lock_guard lock(gEventMutex);
        gEvents.push_back(event);
        observer = gHookObserver;
    } catch (...) {}
    if (observer) observer(event);
}

// The declared vector scale, or a refusal (counted) when it is no use.
bool TakeScale(Call& call, float x, float y) noexcept
{
    if (!UsableScale(x, y)) return false;
    call.motionScaleX = x;
    call.motionScaleY = y;
    return true;
}

// ---------------------------------------------------------------- FidelityFX API (FSR 3.1, FSR 4)
struct FfxModule
{
    abi::ffx::CreateFn create = nullptr;
    abi::ffx::DestroyFn destroy = nullptr;
    abi::ffx::ConfigureFn configure = nullptr;
    abi::ffx::QueryFn query = nullptr;
    abi::ffx::DispatchFn dispatch = nullptr;
};
constexpr size_t kFfxSlots = 4;
std::array<FfxModule, kFfxSlots> gFfx{};
size_t gFfxCount = 0;

std::mutex gContextMutex;
std::unordered_map<void*, uint32_t> gFfxFlags;              // upscale context -> its creation flags
std::unordered_map<void*, bool> gFfxGeneration;             // frame generation context passed on -> on

bool FfxFlags(void* context, uint32_t& flags) noexcept
{
    std::lock_guard lock(gContextMutex);
    const auto found = gFfxFlags.find(context);
    if (found == gFfxFlags.end()) return false;
    flags = found->second;
    return true;
}

// The game's FidelityFX frame generation on any context passed on.
void FrameGenerationSwitched(void* context, bool on) noexcept
{
    bool any = false, changed = false;
    {
        std::lock_guard lock(gContextMutex);
        auto& entry = gFfxGeneration[context];
        changed = entry != on;
        entry = on;
        for (const auto& [key, value] : gFfxGeneration) any = any || value;
    }
    if (!changed) return;
    internal::Log(L"the game's own FSR frame generation is %ls on a context it runs itself (any on: %d)", on ? L"on" : L"off", any);
    if (const FgSwitched observer = gFgSwitched.load(std::memory_order_acquire)) observer(any);
}

Answer FfxUpscale(void* context, const abi::ffx::DispatchUpscale& d) noexcept
{
    if (!d.commandList || !d.color.resource || !d.depth.resource || !d.motionVectors.resource || !d.output.resource)
        return Answer::eNotTaken;
    Call call;
    call.runtime = Runtime::eFsr;
    call.context = context;
    call.list = static_cast<ID3D12GraphicsCommandList*>(d.commandList);
    uint32_t flags = 0;
    call.flagsKnown = FfxFlags(context, flags);
    uint32_t colorState = 0, depthState = 0, motionState = 0, outputState = 0;
    if (!FfxState(d.color.state, colorState) || !FfxState(d.depth.state, depthState) || !FfxState(d.motionVectors.state, motionState)
        || !FfxState(d.output.state, outputState)) {
        internal::CountRefused();
        return Answer::eNotTaken;
    }
    auto* const output = static_cast<ID3D12Resource*>(d.output.resource);
    auto* const motion = static_cast<ID3D12Resource*>(d.motionVectors.resource);
    const D3D12_RESOURCE_DESC outputDesc = output->GetDesc(), motionDesc = motion->GetDesc();
    const uint32_t outputWidth = d.upscaleSize.width ? d.upscaleSize.width : uint32_t(outputDesc.Width);
    const uint32_t outputHeight = d.upscaleSize.height ? d.upscaleSize.height : outputDesc.Height;
    call.displayMotion = call.flagsKnown ? (flags & abi::ffx::kDisplayResolutionMv) != 0
        : LooksDisplayResolution(uint32_t(motionDesc.Width), d.renderSize.width, outputWidth);
    const Extent motionExtent = MotionExtent(call.displayMotion, d.renderSize.width, d.renderSize.height, outputWidth, outputHeight,
        uint32_t(motionDesc.Width), motionDesc.Height);
    if (!Part(static_cast<ID3D12Resource*>(d.color.resource), colorState, 0, 0, d.renderSize.width, d.renderSize.height, call.color)
        || !Part(static_cast<ID3D12Resource*>(d.depth.resource), depthState, 0, 0, d.renderSize.width, d.renderSize.height, call.depth)
        || !Part(motion, motionState, 0, 0, motionExtent.width, motionExtent.height, call.motion)
        || !Part(output, outputState, 0, 0, outputWidth, outputHeight, call.output)
        || !TakeScale(call, d.motionVectorScale.x, d.motionVectorScale.y)) {
        internal::CountRefused();
        return Answer::eNotTaken;
    }
    uint32_t exposureState = 0;
    if (d.exposure.resource && FfxState(d.exposure.state, exposureState))
        Whole(static_cast<ID3D12Resource*>(d.exposure.resource), exposureState, call.exposure);
    call.preExposure = d.preExposure > 0.0f ? d.preExposure : 1.0f;
    call.jitterX = d.jitterOffset.x;
    call.jitterY = d.jitterOffset.y;
    call.reset = d.reset;
    call.inverted = (flags & abi::ffx::kDepthInverted) != 0;
    call.infinite = (flags & abi::ffx::kDepthInfinite) != 0;
    call.hdr = (flags & abi::ffx::kHdr) != 0;
    call.autoExposure = (flags & abi::ffx::kAutoExposure) != 0;
    call.jitteredMotion = (flags & abi::ffx::kJitteredMv) != 0;
    call.cameraNear = d.cameraNear;
    call.cameraFar = d.cameraFar;
    call.cameraFovY = d.cameraFovAngleVertical;
    call.frameTimeMs = d.frameTimeDelta;
    return Deliver(call);
}

template<size_t Slot> uint32_t FfxCreateHook(void** context, abi::ffx::Header* desc, const void* allocation)
{
    const auto create = gFfx[Slot].create;
    if (!create) return abi::ffx::kError;
    if (internal::Inside()) return create(context, desc, allocation);
    const internal::Nest nest;
    uint32_t result = abi::ffx::kOk;
    if (internal::CreateFfx(context, desc, result)) return result;
    const bool swapChain = internal::FindFfx(desc, abi::ffx::kCreateSwapChainForHwndDx12)
        || internal::FindFfx(desc, abi::ffx::kCreateSwapChainNewDx12) || internal::FindFfx(desc, abi::ffx::kCreateSwapChainWrapDx12);
    if (swapChain) {
        // The runtime's own frame-generation chain: the feed leaves it alone (InsideFrameGeneration).
        const internal::FrameGenerationCreate inside;
        return create(context, desc, allocation);
    }
    result = create(context, desc, allocation);
    if (result == abi::ffx::kOk && context && *context) {
        if (const auto* upscale = reinterpret_cast<const abi::ffx::CreateUpscale*>(internal::FindFfx(desc, abi::ffx::kCreateUpscale))) {
            std::lock_guard lock(gContextMutex);
            gFfxFlags[*context] = upscale->flags;
        } else if (internal::FindFfx(desc, abi::ffx::kCreateFrameGeneration)) {
            std::lock_guard lock(gContextMutex);
            gFfxGeneration[*context] = false;
        }
    }
    return result;
}

template<size_t Slot> uint32_t FfxDestroyHook(void** context, const void* allocation)
{
    const auto destroy = gFfx[Slot].destroy;
    if (!destroy) return abi::ffx::kError;
    if (internal::Inside()) return destroy(context, allocation);
    const internal::Nest nest;
    if (context && internal::TakenFfx(*context)) return internal::DestroyFfx(context);
    if (context && *context) {
        bool generation = false;
        {
            std::lock_guard lock(gContextMutex);
            gFfxFlags.erase(*context);
            const auto found = gFfxGeneration.find(*context);
            generation = found != gFfxGeneration.end() && found->second;
        }
        if (generation) FrameGenerationSwitched(*context, false);
        std::lock_guard lock(gContextMutex);
        gFfxGeneration.erase(*context);
    }
    return destroy(context, allocation);
}

template<size_t Slot> uint32_t FfxConfigureHook(void** context, const abi::ffx::Header* desc)
{
    const auto configure = gFfx[Slot].configure;
    if (!configure) return abi::ffx::kError;
    if (internal::Inside()) return configure(context, desc);
    const internal::Nest nest;
    if (context && internal::TakenFfx(*context)) return internal::ConfigureFfx(*context, desc);
    if (const auto* fg = reinterpret_cast<const abi::ffx::ConfigureFrameGeneration*>(
            internal::FindFfx(desc, abi::ffx::kConfigureFrameGeneration)))
        if (context && *context) FrameGenerationSwitched(*context, fg->frameGenerationEnabled);
    return configure(context, desc);
}

template<size_t Slot> uint32_t FfxQueryHook(void** context, abi::ffx::Header* desc)
{
    const auto query = gFfx[Slot].query;
    if (!query) return abi::ffx::kError;
    if (internal::Inside()) return query(context, desc);
    const internal::Nest nest;
    if (context && internal::TakenFfx(*context)) return internal::QueryFfx(*context, desc);
    return query(context, desc);
}

template<size_t Slot> uint32_t FfxDispatchHook(void** context, const abi::ffx::Header* desc)
{
    const auto dispatch = gFfx[Slot].dispatch;
    if (!dispatch) return abi::ffx::kError;
    if (internal::Inside()) return dispatch(context, desc);
    const internal::Nest nest;
    if (context && internal::TakenFfx(*context)) return internal::DispatchFfx(*context, desc);
    if (const auto* upscale = reinterpret_cast<const abi::ffx::DispatchUpscale*>(internal::FindFfx(desc, abi::ffx::kDispatchUpscale))) {
        try {
            if (FfxUpscale(context ? *context : nullptr, *upscale) == Answer::eReplaced) return abi::ffx::kOk;
        } catch (...) {}
    }
    return dispatch(context, desc);
}

constexpr abi::ffx::CreateFn kFfxCreate[] = {&FfxCreateHook<0>, &FfxCreateHook<1>, &FfxCreateHook<2>, &FfxCreateHook<3>};
constexpr abi::ffx::DestroyFn kFfxDestroy[] = {&FfxDestroyHook<0>, &FfxDestroyHook<1>, &FfxDestroyHook<2>, &FfxDestroyHook<3>};
constexpr abi::ffx::ConfigureFn kFfxConfigure[] = {&FfxConfigureHook<0>, &FfxConfigureHook<1>, &FfxConfigureHook<2>, &FfxConfigureHook<3>};
constexpr abi::ffx::QueryFn kFfxQuery[] = {&FfxQueryHook<0>, &FfxQueryHook<1>, &FfxQueryHook<2>, &FfxQueryHook<3>};
constexpr abi::ffx::DispatchFn kFfxDispatch[] = {&FfxDispatchHook<0>, &FfxDispatchHook<1>, &FfxDispatchHook<2>, &FfxDispatchHook<3>};

bool HookFfx(HMODULE module) noexcept
{
    size_t slot = 0;
    {
        std::lock_guard lock(gHookMutex);
        if (gFfxCount >= kFfxSlots) return false;
        slot = gFfxCount++;
    }
    FfxModule& entry = gFfx[slot];
    // Creation, destruction, configuration and queries first: the dispatch reads their records.
    bool hooked = internal::HookExport(module, "ffxCreateContext", reinterpret_cast<void*>(kFfxCreate[slot]), reinterpret_cast<void**>(&entry.create));
    hooked = internal::HookExport(module, "ffxDestroyContext", reinterpret_cast<void*>(kFfxDestroy[slot]), reinterpret_cast<void**>(&entry.destroy)) && hooked;
    hooked = internal::HookExport(module, "ffxConfigure", reinterpret_cast<void*>(kFfxConfigure[slot]), reinterpret_cast<void**>(&entry.configure)) && hooked;
    internal::HookExport(module, "ffxQuery", reinterpret_cast<void*>(kFfxQuery[slot]), reinterpret_cast<void**>(&entry.query));
    if (hooked)
        internal::HookExport(module, "ffxDispatch", reinterpret_cast<void*>(kFfxDispatch[slot]), reinterpret_cast<void**>(&entry.dispatch));
    // A partial set keeps its trampolines (they forward); its slot stays taken.
    internal::Log(L"hooked the FidelityFX API in %ls (complete=%d)", BaseName(module).c_str(), entry.dispatch != nullptr);
    Report(Runtime::eFsr, module, entry.dispatch != nullptr, false);
    return true;
}

// ---------------------------------------------------------------- the FidelityFX API on Vulkan (V1.8.1, amd_fidelityfx_vk.dll)
// The game's FSR always runs; its inputs are copied for the generator first. AMD's own frame generation there is left
// alone: its swap chain is made inside FrameGenerationCreate, so the feed does not take it (live.cpp CreateVulkan).
struct FfxVkModule { abi::ffx::CreateFn create = nullptr; abi::ffx::DestroyFn destroy = nullptr; abi::ffx::DispatchFn dispatch = nullptr; };
constexpr size_t kFfxVkSlots = 2;
std::array<FfxVkModule, kFfxVkSlots> gFfxVk{};
size_t gFfxVkCount = 0;
std::unordered_map<void*, FsrSetup> gFfxVkContexts;          // under gContextMutex

// One call as read, or why not (told once): handed to the Vulkan feed.
void DeliverVk(CallVkHandler handler, const CallVk& call, const char* why, const wchar_t* name) noexcept
{
    if (why) {
        internal::CountRefused();
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) internal::Log(L"the game's %ls call on Vulkan is not read: %hs", name, why);
        return;
    }
    internal::Count(call.runtime);
    handler(call);
}

template<size_t Slot> uint32_t FfxVkCreateHook(void** context, abi::ffx::Header* desc, const void* allocation)
{
    const auto create = gFfxVk[Slot].create;
    if (!create) return abi::ffx::kError;
    if (internal::FindFfx(desc, abi::ffx::kCreateSwapChainVk)) {
        const internal::FrameGenerationCreate inside;
        return create(context, desc, allocation);
    }
    const uint32_t result = create(context, desc, allocation);
    if (result == abi::ffx::kOk && context && *context)
        if (const auto* upscale = reinterpret_cast<const abi::ffx::CreateUpscale*>(internal::FindFfx(desc, abi::ffx::kCreateUpscale))) {
            try {
                std::lock_guard lock(gContextMutex);
                gFfxVkContexts[*context] = FsrSetup{true, upscale->flags, upscale->maxUpscaleSize.width, upscale->maxUpscaleSize.height};
            } catch (...) {}
        }
    return result;
}
template<size_t Slot> uint32_t FfxVkDestroyHook(void** context, const void* allocation)
{
    const auto destroy = gFfxVk[Slot].destroy;
    if (!destroy) return abi::ffx::kError;
    if (context && *context) {
        std::lock_guard lock(gContextMutex);
        gFfxVkContexts.erase(*context);
    }
    return destroy(context, allocation);
}
template<size_t Slot> uint32_t FfxVkDispatchHook(void** context, const abi::ffx::Header* desc)
{
    const auto dispatch = gFfxVk[Slot].dispatch;
    if (!dispatch) return abi::ffx::kError;
    const CallVkHandler handler = gFeedVk.load(std::memory_order_acquire);
    if (handler && !internal::Inside())
        if (const auto* upscale = reinterpret_cast<const abi::ffx::DispatchUpscale*>(internal::FindFfx(desc, abi::ffx::kDispatchUpscale))) {
            const internal::Nest nest;
            try {
                FsrSetup setup;
                if (context && *context) {
                    std::lock_guard lock(gContextMutex);
                    if (const auto found = gFfxVkContexts.find(*context); found != gFfxVkContexts.end()) setup = found->second;
                }
                CallVk call;
                const char* const why = ReadFfxVk(*upscale, setup, call);
                DeliverVk(handler, call, why, L"FSR");
            } catch (...) {}
        }
    return dispatch(context, desc);
}
constexpr abi::ffx::CreateFn kFfxVkCreate[] = {&FfxVkCreateHook<0>, &FfxVkCreateHook<1>};
constexpr abi::ffx::DestroyFn kFfxVkDestroy[] = {&FfxVkDestroyHook<0>, &FfxVkDestroyHook<1>};
constexpr abi::ffx::DispatchFn kFfxVkDispatch[] = {&FfxVkDispatchHook<0>, &FfxVkDispatchHook<1>};

bool HookFfxVk(HMODULE module) noexcept
{
    size_t slot = 0;
    {
        std::lock_guard lock(gHookMutex);
        if (gFfxVkCount >= kFfxVkSlots) return false;
        slot = gFfxVkCount++;
    }
    FfxVkModule& entry = gFfxVk[slot];
    const bool contexts = internal::HookExport(module, "ffxCreateContext", reinterpret_cast<void*>(kFfxVkCreate[slot]), reinterpret_cast<void**>(&entry.create))
        && internal::HookExport(module, "ffxDestroyContext", reinterpret_cast<void*>(kFfxVkDestroy[slot]), reinterpret_cast<void**>(&entry.destroy));
    // Without the contexts' flags the depth's direction would be a guess, so the calls are read only with them.
    const bool hooked = contexts
        && internal::HookExport(module, "ffxDispatch", reinterpret_cast<void*>(kFfxVkDispatch[slot]), reinterpret_cast<void**>(&entry.dispatch));
    internal::Log(L"hooked the FidelityFX API on Vulkan in %ls (complete=%d)", BaseName(module).c_str(), hooked);
    return true;
}

// ---------------------------------------------------------------- FSR 2.1 / 2.2 and FSR 3.0 (the SDKs' own DLLs)
struct Fsr2Module { abi::fsr2::CreateFn create = nullptr; abi::fsr2::DispatchFn dispatch = nullptr; abi::fsr2::DestroyFn destroy = nullptr; };
struct Fsr3Module { abi::fsr3::CreateFn create = nullptr; abi::fsr3::DispatchUpscaleFn dispatch = nullptr; abi::fsr3::DestroyFn destroy = nullptr; };
constexpr size_t kFsrSlots = 2;
std::array<Fsr2Module, kFsrSlots> gFsr2{};
std::array<Fsr3Module, kFsrSlots> gFsr3{};
size_t gFsr2Count = 0, gFsr3Count = 0;
struct FsrContext { uint32_t flags = 0; uint32_t outputWidth = 0, outputHeight = 0; };
std::unordered_map<void*, FsrContext> gFsrContexts;          // FSR 2 and FSR 3.0 contexts (the game's structures)

bool FsrContextOf(void* context, FsrContext& out) noexcept
{
    std::lock_guard lock(gContextMutex);
    const auto found = gFsrContexts.find(context);
    if (found == gFsrContexts.end()) return false;
    out = found->second;
    return true;
}

// The SDK resources of FSR 2 and FSR 3.0 as a Call's: their state mappings differ.
template<typename Resource, typename StateMap>
bool SdkPart(const Resource& resource, StateMap map, uint32_t width, uint32_t height, Image12& out) noexcept
{
    uint32_t state = 0;
    if (!resource.resource || !map(resource.state, state) || !internal::IsD3D12Resource(resource.resource)) return false;
    return Part(static_cast<ID3D12Resource*>(resource.resource), state, 0, 0, width, height, out);
}

template<typename Description, typename Resource, typename StateMap>
Answer SdkUpscale(Runtime runtime, void* context, const Description& d, const Resource& output, StateMap map) noexcept
{
    if (!d.commandList || !internal::IsD3D12List(d.commandList)) return Answer::eNotTaken;   // another backend's
    Call call;
    call.runtime = runtime;
    call.context = context;
    call.list = static_cast<ID3D12GraphicsCommandList*>(d.commandList);
    FsrContext known{};
    call.flagsKnown = FsrContextOf(context, known);
    const uint32_t flags = known.flags;
    uint32_t outputWidth = known.outputWidth, outputHeight = known.outputHeight;
    if ((!outputWidth || !outputHeight) && output.resource && internal::IsD3D12Resource(output.resource)) {
        const D3D12_RESOURCE_DESC desc = static_cast<ID3D12Resource*>(output.resource)->GetDesc();
        outputWidth = uint32_t(desc.Width);
        outputHeight = desc.Height;
    }
    uint32_t motionWidth = 0, motionHeight = 0;
    if (d.motionVectors.resource && internal::IsD3D12Resource(d.motionVectors.resource)) {
        const D3D12_RESOURCE_DESC desc = static_cast<ID3D12Resource*>(d.motionVectors.resource)->GetDesc();
        motionWidth = uint32_t(desc.Width);
        motionHeight = desc.Height;
    }
    call.displayMotion = call.flagsKnown ? (flags & abi::ffx::kDisplayResolutionMv) != 0
        : LooksDisplayResolution(motionWidth, d.renderSize.width, outputWidth);
    const Extent motionExtent = MotionExtent(call.displayMotion, d.renderSize.width, d.renderSize.height, outputWidth, outputHeight,
        motionWidth, motionHeight);
    if (!SdkPart(d.color, map, d.renderSize.width, d.renderSize.height, call.color)
        || !SdkPart(d.depth, map, d.renderSize.width, d.renderSize.height, call.depth)
        || !SdkPart(d.motionVectors, map, motionExtent.width, motionExtent.height, call.motion)
        || !SdkPart(output, map, outputWidth, outputHeight, call.output)
        || !TakeScale(call, d.motionVectorScale.x, d.motionVectorScale.y)) {
        internal::CountRefused();
        return Answer::eNotTaken;
    }
    call.preExposure = d.preExposure > 0.0f ? d.preExposure : 1.0f;
    call.jitterX = d.jitterOffset.x;
    call.jitterY = d.jitterOffset.y;
    call.reset = d.reset;
    // FSR 2's and FSR 3.0's creation flags have the FidelityFX API's bits for these.
    call.inverted = (flags & abi::ffx::kDepthInverted) != 0;
    call.infinite = (flags & abi::ffx::kDepthInfinite) != 0;
    call.hdr = (flags & abi::ffx::kHdr) != 0;
    call.autoExposure = (flags & abi::ffx::kAutoExposure) != 0;
    call.jitteredMotion = (flags & abi::ffx::kJitteredMv) != 0;
    call.cameraNear = d.cameraNear;
    call.cameraFar = d.cameraFar;
    call.cameraFovY = d.cameraFovAngleVertical;
    call.frameTimeMs = d.frameTimeDelta;
    return Deliver(call);
}

template<size_t Slot> int32_t Fsr2CreateHook(void* context, const abi::fsr2::ContextDescriptionHead* description)
{
    const auto create = gFsr2[Slot].create;
    if (!create) return -1;
    const int32_t result = create(context, description);
    if (result == 0 && context && description) {
        std::lock_guard lock(gContextMutex);
        gFsrContexts[context] = FsrContext{description->flags, description->displaySize.width, description->displaySize.height};
    }
    return result;
}
template<size_t Slot> int32_t Fsr2DispatchHook(void* context, const abi::fsr2::DispatchDescription* description)
{
    const auto dispatch = gFsr2[Slot].dispatch;
    if (!dispatch) return -1;
    if (internal::Inside() || !description) return dispatch(context, description);
    const internal::Nest nest;
    // V1.8.1: a Vulkan game's handles are no COM objects: they are read as what they are, and never probed as DirectX's.
    if (const CallVkHandler handler = gFeedVk.load(std::memory_order_acquire)) {
        try {
            FsrContext known{};
            const bool found = FsrContextOf(context, known);
            CallVk call;
            const char* const why = ReadFsr2Vk(*description, FsrSetup{found, known.flags, known.outputWidth, known.outputHeight}, call);
            DeliverVk(handler, call, why, L"FSR 2");
        } catch (...) {}
        return dispatch(context, description);
    }
    try {
        if (SdkUpscale(Runtime::eFsr2, context, *description, description->output, &Fsr2State) == Answer::eReplaced) return 0;
    } catch (...) {}
    return dispatch(context, description);
}
template<size_t Slot> int32_t Fsr2DestroyHook(void* context)
{
    const auto destroy = gFsr2[Slot].destroy;
    if (!destroy) return -1;
    {
        std::lock_guard lock(gContextMutex);
        gFsrContexts.erase(context);
    }
    return destroy(context);
}
template<size_t Slot> int32_t Fsr3CreateHook(void* context, abi::fsr3::ContextDescriptionHead* description)
{
    const auto create = gFsr3[Slot].create;
    if (!create) return -1;
    const int32_t result = create(context, description);
    if (result == 0 && context && description) {
        std::lock_guard lock(gContextMutex);
        gFsrContexts[context] = FsrContext{description->flags, description->upscaleOutputSize.width, description->upscaleOutputSize.height};
    }
    return result;
}
template<size_t Slot> int32_t Fsr3DispatchHook(void* context, const abi::fsr3::DispatchUpscaleDescription* description)
{
    const auto dispatch = gFsr3[Slot].dispatch;
    if (!dispatch) return -1;
    if (internal::Inside() || !description || gFeedVk.load(std::memory_order_acquire)) return dispatch(context, description);
    const internal::Nest nest;
    try {
        if (SdkUpscale(Runtime::eFsr3, context, *description, description->upscaleOutput, &FfxState) == Answer::eReplaced) return 0;
    } catch (...) {}
    return dispatch(context, description);
}
template<size_t Slot> int32_t Fsr3DestroyHook(void* context)
{
    const auto destroy = gFsr3[Slot].destroy;
    if (!destroy) return -1;
    {
        std::lock_guard lock(gContextMutex);
        gFsrContexts.erase(context);
    }
    return destroy(context);
}
constexpr abi::fsr2::CreateFn kFsr2Create[] = {&Fsr2CreateHook<0>, &Fsr2CreateHook<1>};
constexpr abi::fsr2::DispatchFn kFsr2Dispatch[] = {&Fsr2DispatchHook<0>, &Fsr2DispatchHook<1>};
constexpr abi::fsr2::DestroyFn kFsr2Destroy[] = {&Fsr2DestroyHook<0>, &Fsr2DestroyHook<1>};
constexpr abi::fsr3::CreateFn kFsr3Create[] = {&Fsr3CreateHook<0>, &Fsr3CreateHook<1>};
constexpr abi::fsr3::DispatchUpscaleFn kFsr3Dispatch[] = {&Fsr3DispatchHook<0>, &Fsr3DispatchHook<1>};
constexpr abi::fsr3::DestroyFn kFsr3Destroy[] = {&Fsr3DestroyHook<0>, &Fsr3DestroyHook<1>};

bool HookFsr2(HMODULE module) noexcept
{
    size_t slot = 0;
    {
        std::lock_guard lock(gHookMutex);
        if (gFsr2Count >= kFsrSlots) return false;
        slot = gFsr2Count++;
    }
    Fsr2Module& entry = gFsr2[slot];
    internal::HookExport(module, "ffxFsr2ContextCreate", reinterpret_cast<void*>(kFsr2Create[slot]), reinterpret_cast<void**>(&entry.create));
    internal::HookExport(module, "ffxFsr2ContextDestroy", reinterpret_cast<void*>(kFsr2Destroy[slot]), reinterpret_cast<void**>(&entry.destroy));
    internal::HookExport(module, "ffxFsr2ContextDispatch", reinterpret_cast<void*>(kFsr2Dispatch[slot]), reinterpret_cast<void**>(&entry.dispatch));
    internal::Log(L"hooked FSR 2 in %ls (dispatch=%d create=%d)", BaseName(module).c_str(), entry.dispatch != nullptr, entry.create != nullptr);
    return true;
}
bool HookFsr3(HMODULE module) noexcept
{
    size_t slot = 0;
    {
        std::lock_guard lock(gHookMutex);
        if (gFsr3Count >= kFsrSlots) return false;
        slot = gFsr3Count++;
    }
    Fsr3Module& entry = gFsr3[slot];
    internal::HookExport(module, "ffxFsr3ContextCreate", reinterpret_cast<void*>(kFsr3Create[slot]), reinterpret_cast<void**>(&entry.create));
    internal::HookExport(module, "ffxFsr3ContextDestroy", reinterpret_cast<void*>(kFsr3Destroy[slot]), reinterpret_cast<void**>(&entry.destroy));
    internal::HookExport(module, "ffxFsr3ContextDispatchUpscale", reinterpret_cast<void*>(kFsr3Dispatch[slot]), reinterpret_cast<void**>(&entry.dispatch));
    internal::Log(L"hooked FSR 3.0 in %ls (dispatch=%d create=%d)", BaseName(module).c_str(), entry.dispatch != nullptr, entry.create != nullptr);
    return true;
}

// ---------------------------------------------------------------- XeSS Super Resolution (DirectX 12 and 11)
struct XessModule
{
    abi::xess::D3D12ExecuteFn execute12 = nullptr;
    abi::xess::D3D11ExecuteFn execute11 = nullptr;
    abi::xess::VkExecuteFn executeVk = nullptr;
    abi::xess::GetInitParamsFn initParams = nullptr;
    abi::xess::GetScaleFn velocityScale = nullptr;
};
constexpr size_t kXessSlots = 2;
std::array<XessModule, kXessSlots> gXess12{}, gXess11{}, gXessVk{};
size_t gXess12Count = 0, gXess11Count = 0, gXessVkCount = 0;

XessSetup ReadXess(const XessModule& module, void* context) noexcept
{
    XessSetup setup;
    alignas(16) uint8_t buffer[256]{};   // a later libxess may write a longer structure
    if (module.initParams && module.initParams(context, buffer) == 0) {
        const auto* init = reinterpret_cast<const abi::xess::InitParams*>(buffer);
        setup.known = true;
        setup.flags = init->initFlags;
        setup.outputWidth = init->outputResolution.x;
        setup.outputHeight = init->outputResolution.y;
    }
    if (module.velocityScale) module.velocityScale(context, &setup.scaleX, &setup.scaleY);
    return setup;
}

Answer XessUpscale12(const XessModule& module, void* context, void* list, const abi::xess::ExecuteParams& p) noexcept
{
    if (!list || !p.color || !p.velocity || !p.depth || !p.output) return Answer::eNotTaken;
    const XessSetup setup = ReadXess(module, context);
    Call call;
    call.runtime = Runtime::eXess;
    call.context = context;
    call.list = static_cast<ID3D12GraphicsCommandList*>(list);
    call.flagsKnown = setup.known;
    auto* const output = static_cast<ID3D12Resource*>(p.output);
    const D3D12_RESOURCE_DESC outputDesc = output->GetDesc();
    const uint32_t outputWidth = setup.outputWidth ? setup.outputWidth : uint32_t(outputDesc.Width) - p.outputColorBase.x;
    const uint32_t outputHeight = setup.outputHeight ? setup.outputHeight : outputDesc.Height - p.outputColorBase.y;
    call.displayMotion = (setup.flags & abi::xess::kHighResMv) != 0;
    const uint32_t motionWidth = call.displayMotion ? outputWidth : p.inputWidth;
    const uint32_t motionHeight = call.displayMotion ? outputHeight : p.inputHeight;
    // XeSS takes its inputs in NON_PIXEL_SHADER_RESOURCE and writes its output in UNORDERED_ACCESS.
    constexpr uint32_t kRead = 0x40, kWrite = 0x8;
    float scaleX = 1.0f, scaleY = 1.0f;
    XessPixelScale(setup.scaleX, setup.scaleY, (setup.flags & abi::xess::kNdcVelocity) != 0, motionWidth, motionHeight, scaleX, scaleY);
    if (!Part(static_cast<ID3D12Resource*>(p.color), kRead, p.inputColorBase.x, p.inputColorBase.y, p.inputWidth, p.inputHeight, call.color)
        || !Part(static_cast<ID3D12Resource*>(p.depth), kRead, p.inputDepthBase.x, p.inputDepthBase.y, p.inputWidth, p.inputHeight, call.depth)
        || !Part(static_cast<ID3D12Resource*>(p.velocity), kRead, p.inputMotionVectorBase.x, p.inputMotionVectorBase.y, motionWidth,
            motionHeight, call.motion)
        || !Part(output, kWrite, p.outputColorBase.x, p.outputColorBase.y, outputWidth, outputHeight, call.output)
        || !TakeScale(call, scaleX, scaleY)) {
        internal::CountRefused();
        return Answer::eNotTaken;
    }
    if (p.exposureScale && (setup.flags & abi::xess::kExposureTexture)) Whole(static_cast<ID3D12Resource*>(p.exposureScale), kRead, call.exposure);
    call.jitterX = p.jitterOffsetX;
    call.jitterY = p.jitterOffsetY;
    call.reset = p.resetHistory != 0;
    call.inverted = (setup.flags & abi::xess::kInvertedDepth) != 0;
    call.hdr = (setup.flags & abi::xess::kLdrInputColor) == 0;
    call.autoExposure = !(setup.flags & abi::xess::kExposureTexture);
    call.jitteredMotion = (setup.flags & abi::xess::kJitteredMv) != 0;
    return Deliver(call);
}

template<size_t Slot> int32_t Xess12ExecuteHook(void* context, void* list, const abi::xess::ExecuteParams* params)
{
    const XessModule module = gXess12[Slot];
    if (!module.execute12) return -1;
    if (internal::Inside() || !params) return module.execute12(context, list, params);
    const internal::Nest nest;
    try {
        if (XessUpscale12(module, context, list, *params) == Answer::eReplaced) return 0;
    } catch (...) {}
    return module.execute12(context, list, params);
}

Answer XessUpscale11(const XessModule& module, void* context, const abi::xess::ExecuteParams& p) noexcept
{
    const Call11Handler handler = gFeed11.load(std::memory_order_acquire);
    if (!handler || !p.color || !p.velocity || !p.depth || !p.output) return Answer::eNotTaken;
    // Parts that do not start at the origin are not taken (the observer copies whole textures).
    if (p.inputColorBase.x || p.inputColorBase.y || p.inputDepthBase.x || p.inputDepthBase.y || p.inputMotionVectorBase.x
        || p.inputMotionVectorBase.y || p.outputColorBase.x || p.outputColorBase.y) {
        internal::CountRefused();
        return Answer::eNotTaken;
    }
    const XessSetup setup = ReadXess(module, context);
    Call11 call;
    call.color = static_cast<ID3D11Resource*>(p.color);
    call.depth = static_cast<ID3D11Resource*>(p.depth);
    call.motion = static_cast<ID3D11Resource*>(p.velocity);
    call.output = static_cast<ID3D11Resource*>(p.output);
    call.renderWidth = p.inputWidth;
    call.renderHeight = p.inputHeight;
    call.outputWidth = setup.outputWidth;
    call.outputHeight = setup.outputHeight;
    const bool high = (setup.flags & abi::xess::kHighResMv) != 0;
    call.motionWidth = high ? setup.outputWidth : p.inputWidth;
    call.motionHeight = high ? setup.outputHeight : p.inputHeight;
    float scaleX = 1.0f, scaleY = 1.0f;
    XessPixelScale(setup.scaleX, setup.scaleY, (setup.flags & abi::xess::kNdcVelocity) != 0, call.motionWidth, call.motionHeight,
        scaleX, scaleY);
    if (!UsableScale(scaleX, scaleY) || !call.renderWidth || !call.renderHeight || !call.motionWidth || !call.motionHeight) {
        internal::CountRefused();
        return Answer::eNotTaken;
    }
    call.motionScaleX = scaleX;
    call.motionScaleY = scaleY;
    call.jitterX = p.jitterOffsetX;
    call.jitterY = p.jitterOffsetY;
    call.reset = p.resetHistory != 0;
    call.flagsKnown = setup.known;
    call.inverted = (setup.flags & abi::xess::kInvertedDepth) != 0;
    call.hdr = (setup.flags & abi::xess::kLdrInputColor) == 0;
    internal::Count(Runtime::eXess11);
    const Answer answer = handler(call);
    if (answer == Answer::eReplaced) gReplaced.fetch_add(1, std::memory_order_relaxed);
    return answer;
}

template<size_t Slot> int32_t Xess11ExecuteHook(void* context, const abi::xess::ExecuteParams* params)
{
    const XessModule module = gXess11[Slot];
    if (!module.execute11) return -1;
    if (internal::Inside() || !params) return module.execute11(context, params);
    const internal::Nest nest;
    try {
        if (XessUpscale11(module, context, *params) == Answer::eReplaced) return 0;
    } catch (...) {}
    return module.execute11(context, params);
}
// V1.8.1: XeSS on Vulkan. Its inputs are copied for the generator; XeSS itself always runs.
template<size_t Slot> int32_t XessVkExecuteHook(void* context, void* command, const abi::xess::VkExecuteParams* params)
{
    const XessModule module = gXessVk[Slot];
    if (!module.executeVk) return -1;
    const CallVkHandler handler = gFeedVk.load(std::memory_order_acquire);
    if (handler && command && params && !internal::Inside()) {
        const internal::Nest nest;
        try {
            CallVk call;
            if (const char* const why = ReadXessVk(*params, ReadXess(module, context), call)) {
                internal::CountRefused();
                static std::atomic<bool> told{false};
                if (!told.exchange(true)) internal::Log(L"the game's XeSS call on Vulkan is not read: %hs", why);
            } else {
                call.command = command;
                internal::Count(Runtime::eXess);
                handler(call);
            }
        } catch (...) {}
    }
    return module.executeVk(context, command, params);
}
constexpr abi::xess::VkExecuteFn kXessVkExecute[] = {&XessVkExecuteHook<0>, &XessVkExecuteHook<1>};
constexpr abi::xess::D3D12ExecuteFn kXess12Execute[] = {&Xess12ExecuteHook<0>, &Xess12ExecuteHook<1>};
constexpr abi::xess::D3D11ExecuteFn kXess11Execute[] = {&Xess11ExecuteHook<0>, &Xess11ExecuteHook<1>};

bool XessVersionOk(HMODULE module, abi::xess::Version& version) noexcept
{
    const auto get = reinterpret_cast<abi::xess::GetVersionFn>(GetProcAddress(module, "xessGetVersion"));
    version = {};
    return get && get(&version) == 0 && version.major >= 1 && version.major <= 3;
}
bool HookXessVk(HMODULE module) noexcept
{
    abi::xess::Version version{};
    if (!XessVersionOk(module, version)) {
        internal::Log(L"XeSS on Vulkan in %ls not hooked: version %u.%u", BaseName(module).c_str(), unsigned(version.major), unsigned(version.minor));
        return true;
    }
    size_t slot = 0;
    {
        std::lock_guard lock(gHookMutex);
        if (gXessVkCount >= kXessSlots) return false;
        slot = gXessVkCount++;
    }
    XessModule& entry = gXessVk[slot];
    entry.initParams = reinterpret_cast<abi::xess::GetInitParamsFn>(GetProcAddress(module, "xessVKGetInitParams"));
    entry.velocityScale = reinterpret_cast<abi::xess::GetScaleFn>(GetProcAddress(module, "xessGetVelocityScale"));
    const bool hooked = internal::HookExport(module, "xessVKExecute", reinterpret_cast<void*>(kXessVkExecute[slot]),
        reinterpret_cast<void**>(&entry.executeVk));
    internal::Log(L"hooked XeSS %u.%u.%u (Vulkan) in %ls: %d", unsigned(version.major), unsigned(version.minor), unsigned(version.patch),
        BaseName(module).c_str(), hooked);
    return true;
}
bool HookXess(HMODULE module, bool d3d12) noexcept
{
    abi::xess::Version version{};
    if (!XessVersionOk(module, version)) {
        internal::Log(L"XeSS in %ls not hooked: version %u.%u", BaseName(module).c_str(), unsigned(version.major), unsigned(version.minor));
        Report(d3d12 ? Runtime::eXess : Runtime::eXess11, module, false, true, &version);
        return true;   // seen; nothing to do with it
    }
    size_t slot = 0;
    {
        std::lock_guard lock(gHookMutex);
        size_t& count = d3d12 ? gXess12Count : gXess11Count;
        if (count >= kXessSlots) return false;
        slot = count++;
    }
    XessModule& entry = d3d12 ? gXess12[slot] : gXess11[slot];
    entry.initParams = reinterpret_cast<abi::xess::GetInitParamsFn>(GetProcAddress(module, d3d12 ? "xessD3D12GetInitParams" : "xessD3D11GetInitParams"));
    entry.velocityScale = reinterpret_cast<abi::xess::GetScaleFn>(GetProcAddress(module, "xessGetVelocityScale"));
    const bool hooked = d3d12
        ? internal::HookExport(module, "xessD3D12Execute", reinterpret_cast<void*>(kXess12Execute[slot]), reinterpret_cast<void**>(&entry.execute12))
        : internal::HookExport(module, "xessD3D11Execute", reinterpret_cast<void*>(kXess11Execute[slot]), reinterpret_cast<void**>(&entry.execute11));
    internal::Log(L"hooked XeSS %u.%u.%u (%ls) in %ls: %d", unsigned(version.major), unsigned(version.minor), unsigned(version.patch),
        d3d12 ? L"DirectX 12" : L"DirectX 11", BaseName(module).c_str(), hooked);
    if (hooked) Report(d3d12 ? Runtime::eXess : Runtime::eXess11, module, true, false, &version);
    return true;
}

// ---------------------------------------------------------------- stack check for InsideFrameGeneration
bool FrameGenerationModule(HMODULE module) noexcept
{
    try {
        const std::wstring name = Lower(BaseName(module));
        if (!StartsWith(name, L"amd_fidelityfx") && !StartsWith(name, L"ffx_backend") && !StartsWith(name, L"ffx_fsr3")
            && !StartsWith(name, L"ffx_frameinterpolation") && !StartsWith(name, L"libxess_fg"))
            return false;
        return !OwnFolder(module);
    } catch (...) { return false; }
}
}

// ---------------------------------------------------------------- internal (shared with game_inputs_fg.cpp)
namespace internal
{
void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[900]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"GAME_INPUTS ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}
void Count(Runtime runtime) noexcept
{
    const uint32_t index = uint32_t(runtime);
    if (index >= kRuntimes) return;
    if (gCalls[index].fetch_add(1, std::memory_order_relaxed) == 0)
        Log(L"first %hs call read", RuntimeName(runtime));
    gLast.store(index, std::memory_order_relaxed);
}
void CountRefused() noexcept
{
    if (gRefused.fetch_add(1, std::memory_order_relaxed) == 0) Log(L"a call could not be read (its layout or resources); it goes to the game's runtime as it is");
}
bool HookExport(HMODULE module, const char* name, void* detour, void** original) noexcept
{
    try {
        void* const target = reinterpret_cast<void*>(GetProcAddress(module, name));
        HMODULE owner = nullptr;
        if (!target || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(target), &owner) || owner != module)
            return false;
        std::lock_guard lock(gHookMutex);
        if (gHooked.contains(target)) return false;
        if (MH_CreateHook(target, detour, original) != MH_OK) return false;
        if (MH_EnableHook(target) != MH_OK) {
            MH_RemoveHook(target);
            return false;
        }
        gHooked.insert(target);
        return true;
    } catch (...) { return false; }
}
bool Inside() noexcept { return tInside > 0; }
Nest::Nest() noexcept { ++tInside; }
Nest::~Nest() noexcept { --tInside; }
FrameGenerationCreate::FrameGenerationCreate() noexcept { ++tFrameGenerationCreate; }
FrameGenerationCreate::~FrameGenerationCreate() noexcept { --tFrameGenerationCreate; }
TakingOver::TakingOver() noexcept { ++tTakingOver; }
TakingOver::~TakingOver() noexcept { --tTakingOver; }
bool TakingOverNow() noexcept { return tTakingOver > 0; }

namespace
{
bool QueryUnknown(void* pointer, REFIID iid) noexcept
{
    __try {
        void* object = nullptr;
        if (FAILED(static_cast<IUnknown*>(pointer)->QueryInterface(iid, &object)) || !object) return false;
        static_cast<IUnknown*>(object)->Release();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
}
bool IsD3D12Resource(void* pointer) noexcept { return pointer && QueryUnknown(pointer, __uuidof(ID3D12Resource)); }
bool IsD3D12List(void* pointer) noexcept { return pointer && QueryUnknown(pointer, __uuidof(ID3D12GraphicsCommandList)); }

const abi::ffx::Header* FindFfx(const abi::ffx::Header* desc, uint64_t type) noexcept
{
    __try {
        for (int i = 0; desc && i < 16; ++i, desc = desc->next)
            if (desc->type == type) return desc;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}
}

// ---------------------------------------------------------------- public
OwnWork::OwnWork() noexcept { ++tInside; }
OwnWork::~OwnWork() noexcept { --tInside; }

void SetFeedHandler(CallHandler handler, Wanted wanted) noexcept
{
    gFeedWanted.store(wanted, std::memory_order_release);
    gFeed.store(handler, std::memory_order_release);
}
void SetXemfgObserver(CallObserver observer, Wanted wanted) noexcept
{
    gXemfgWanted.store(wanted, std::memory_order_release);
    gXemfg.store(observer, std::memory_order_release);
}
void SetFrameGenerationObserver(FgSwitched observer) noexcept { gFgSwitched.store(observer, std::memory_order_release); }
void SetHookObserver(HookObserver observer) noexcept
{
    std::vector<HookEvent> past;
    try {
        std::lock_guard lock(gEventMutex);
        gHookObserver = observer;
        past = gEvents;
    } catch (...) {}
    if (observer)
        for (const HookEvent& event : past) observer(event);
}
void SetFeedHandlerVk(CallVkHandler handler) noexcept { gFeedVk.store(handler, std::memory_order_release); }
void SetFeedHandler11(Call11Handler handler) noexcept { gFeed11.store(handler, std::memory_order_release); }

void OnDlssEvaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* parameters) noexcept
{
    if (!list || !parameters || !gFeed.load(std::memory_order_acquire)) return;
    // The mod's own DLSS (the feed evaluating it through the seat's Streamline, at a game's call or its own frame).
    if (internal::Inside()) return;
    // Anything the seat's Streamline evaluates, on any thread (gameinputs.2 in KSP2, 5 Dec: DLSS-G's evaluation on
    // Streamline's worker still named the feed's DLSS inputs, was read as the game's DLSS, switched the feed's DLSS
    // off and freed them; the next one read freed textures and the game went down).
    if (FromStreamline()) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            internal::Log(L"an NGX evaluation made by Streamline (the seat's own) is not read as the game's DLSS");
        return;
    }
    try {
        ID3D12Resource *depth = nullptr, *motion = nullptr, *color = nullptr, *output = nullptr;
        if (NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_Depth, &depth)) || !depth
            || NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_MotionVectors, &motion)) || !motion
            || NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_Color, &color)) || !color
            || NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_Output, &output)) || !output)
            return;   // not an upscaling evaluation (frame generation, DLSS 5 and others carry other names)
        // A parameter block may name textures of an earlier evaluation: each must still be one.
        if (!internal::IsD3D12List(list) || !internal::IsD3D12Resource(depth) || !internal::IsD3D12Resource(motion)
            || !internal::IsD3D12Resource(color) || !internal::IsD3D12Resource(output)) {
            internal::CountRefused();
            return;
        }
        Call call;
        call.runtime = Runtime::eDlss;
        call.list = list;
        int flags = 0;
        bool lowRes = true;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags))) {
            call.flagsKnown = true;
            call.inverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
            lowRes = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
            call.hdr = (flags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0;
            call.autoExposure = (flags & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) != 0;
            call.jitteredMotion = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) != 0;
        }
        unsigned int value = 0;
        uint32_t width = 0, height = 0, outputWidth = 0, outputHeight = 0;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &value))) width = value;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &value))) height = value;
        if (!width || !height) {
            if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Width, &value))) width = value;
            if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Height, &value))) height = value;
        }
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_OutWidth, &value))) outputWidth = value;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_OutHeight, &value))) outputHeight = value;
        const D3D12_RESOURCE_DESC depthDesc = depth->GetDesc(), outputDesc = output->GetDesc();
        if (!width || !height) { width = uint32_t(depthDesc.Width); height = depthDesc.Height; }
        if (!outputWidth || !outputHeight) { outputWidth = uint32_t(outputDesc.Width); outputHeight = outputDesc.Height; }
        call.displayMotion = !lowRes;
        const uint32_t motionWidth = call.displayMotion ? outputWidth : width;
        const uint32_t motionHeight = call.displayMotion ? outputHeight : height;
        // NGX's DLSS takes its inputs in NON_PIXEL_SHADER_RESOURCE and writes its output in UNORDERED_ACCESS.
        constexpr uint32_t kRead = 0x40, kWrite = 0x8;
        float scaleX = 1.0f, scaleY = 1.0f, number = 0.0f;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &number)) && number != 0.0f) scaleX = number;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &number)) && number != 0.0f) scaleY = number;
        if (!Part(color, kRead, 0, 0, width, height, call.color) || !Part(depth, kRead, 0, 0, width, height, call.depth)
            || !Part(motion, kRead, 0, 0, motionWidth, motionHeight, call.motion)
            || !Part(output, kWrite, 0, 0, outputWidth, outputHeight, call.output) || !TakeScale(call, scaleX, scaleY)) {
            internal::CountRefused();
            return;
        }
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &number))) call.jitterX = number;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &number))) call.jitterY = number;
        int reset = 0;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Reset, &reset))) call.reset = reset != 0;
        Deliver(call);
    } catch (...) {}
}

void OnDlssEvaluate11(ID3D11DeviceContext* context, const NVSDK_NGX_Parameter* parameters) noexcept
{
    const Call11Handler handler = gFeed11.load(std::memory_order_acquire);
    if (!handler || !context || !parameters || internal::Inside() || optiscaler_host::Detected()) return;
    try {
        Call11 call;
        if (!dlss11::Read(parameters, call)) return;
        // The observer copies on the immediate context, where a deferred one's DLSS has not run yet.
        if (call.inputs && context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
            call.inputs = false;
            call.why = "deferred_context";
        }
        if (call.inputs) internal::Count(Runtime::eDlss);
        else internal::CountRefused();
        handler(call);
    } catch (...) {}
}

void Discover() noexcept
{
    if (single_overlay::native::InsideLoader() || optiscaler_host::Detected()) return;
    const bool feed = Asked(gFeedWanted), xemfg = Asked(gXemfgWanted);
    if (!feed && !xemfg) return;
    try {
        std::vector<HMODULE> modules;
        xess_mod::ModuleListStats listing;
        if (!xess_mod::LoadedModules(modules, listing, xess_mod::ToolhelpList::eFallback)) return;
        std::lock_guard lock(gDiscoveryMutex);
        // Per module, the kinds of hooks placed so far: the XeMFG host's (the FidelityFX API and XeSS on DirectX 12)
        // may come before the feed wants its own (the others), so a module is looked at again until all are placed.
        enum : uint32_t { kFfx = 1, kXess12 = 2, kXess11 = 4, kFsr2 = 8, kFsr3 = 16, kXefg = 32, kXessVk = 64, kFfxVk = 128 };
        static std::unordered_map<HMODULE, uint32_t> done;
        static bool initialised = false;
        if (!initialised) {
            const MH_STATUS status = MH_Initialize();
            if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) return;
            initialised = true;
        }
        for (const HMODULE module : modules) {
            if (!module || module == single_module::Self()) continue;
            const auto found = done.find(module);
            if (found != done.end() && found->second == UINT32_MAX) continue;
            uint32_t present = 0;
            if (GetProcAddress(module, "ffxDispatch") && GetProcAddress(module, "ffxCreateContext")) present |= kFfx;
            if (GetProcAddress(module, "xessD3D12Execute") && GetProcAddress(module, "xessGetVersion")) present |= kXess12;
            else if (GetProcAddress(module, "xessD3D11Execute") && GetProcAddress(module, "xessGetVersion")) present |= kXess11;
            if (GetProcAddress(module, "xessVKExecute") && GetProcAddress(module, "xessGetVersion")) present |= kXessVk;
            if (GetProcAddress(module, "ffxFsr2ContextDispatch") && GetProcAddress(module, "ffxFsr2ContextCreate")) present |= kFsr2;
            if (GetProcAddress(module, "ffxFsr3ContextDispatchUpscale") && GetProcAddress(module, "ffxFsr3ContextCreate")) present |= kFsr3;
            if (GetProcAddress(module, "xefgSwapChainD3D12CreateContext")) present |= kXefg;
            const std::wstring name = present ? Lower(BaseName(module)) : std::wstring();
            if (present & kFfx)
                if (!StartsWith(name, L"amd_fidelityfx") || name.find(L"dx12") == std::wstring::npos) {
                    present &= ~uint32_t(kFfx);
                    if (StartsWith(name, L"amd_fidelityfx") && name.find(L"_vk") != std::wstring::npos) present |= kFfxVk;
                }
            if (!present || OwnFolder(module)) {
                done[module] = UINT32_MAX;
                continue;
            }
            uint32_t& placed = done[module];
            // The kinds that can be placed now: the feed's only once it wants them, and XeSS's and FSR's on Vulkan only once
            // a Vulkan game's feed has set its handler (the module may have been seen before that).
            uint32_t allowed = feed ? ~0u : uint32_t(kFfx | kXess12);
            if (!gFeedVk.load(std::memory_order_acquire)) allowed &= ~uint32_t(kXessVk | kFfxVk);
            const uint32_t wanted = present & allowed & ~placed;
            if (!wanted) continue;
            // Hooked modules stay loaded for the process (the trampolines point into them).
            HMODULE pinned = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(module), &pinned) || pinned != module)
                continue;
            if (!placed) gHookedModules.fetch_add(1, std::memory_order_relaxed);
            if ((wanted & kFfx) && HookFfx(module)) placed |= kFfx;
            if ((wanted & kXess12) && HookXess(module, true)) placed |= kXess12;
            if ((wanted & kXess11) && HookXess(module, false)) placed |= kXess11;
            if ((wanted & kXessVk) && HookXessVk(module)) placed |= kXessVk;
            if ((wanted & kFfxVk) && HookFfxVk(module)) placed |= kFfxVk;
            if ((wanted & kFsr2) && HookFsr2(module)) placed |= kFsr2;
            if ((wanted & kFsr3) && HookFsr3(module)) placed |= kFsr3;
            if (wanted & kXefg) {
                internal::HookXefg(module);
                placed |= kXefg;
            }
            if ((placed & present) == present) placed = UINT32_MAX;
        }
    } catch (...) {}
}

bool InsideFrameGeneration() noexcept
{
    if (tTakingOver > 0) return false;
    if (tFrameGenerationCreate > 0) return true;
    try {
        void* frames[48]{};
        const USHORT count = RtlCaptureStackBackTrace(1, USHORT(std::size(frames)), frames, nullptr);
        HMODULE last = nullptr;
        for (USHORT i = 0; i < count; ++i) {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    static_cast<LPCWSTR>(frames[i]), &module) || !module || module == last)
                continue;
            last = module;
            if (FrameGenerationModule(module)) return true;
        }
    } catch (...) {}
    return false;
}

Status Snapshot() noexcept
{
    Status status;
    status.hooked = gHookedModules.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < kRuntimes; ++i) status.calls[i] = gCalls[i].load(std::memory_order_relaxed);
    status.replaced = gReplaced.load(std::memory_order_relaxed);
    status.refused = gRefused.load(std::memory_order_relaxed);
    status.last = Runtime(gLast.load(std::memory_order_relaxed));
    internal::FgStatus(status.takenOver, status.takeoverWhy);
    {
        std::lock_guard lock(gContextMutex);
        for (const auto& [key, on] : gFfxGeneration) status.gameFrameGeneration = status.gameFrameGeneration || on;
    }
    return status;
}
}
