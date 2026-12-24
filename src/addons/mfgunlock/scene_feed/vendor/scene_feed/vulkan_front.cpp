// SceneFeed live: the Vulkan front of the bridge (vulkan_front.h).
#include "scene_feed/vulkan_front.h"
#include "scene_feed/bridge_back.h"
#include "scene_feed/vulkan_front_device.h"
#include "scene_feed/vulkan_input_ring.h"
#include "scene_feed/vulkan_observer.h"
#include "scene_feed/vulkan_observer_policy.h"
#include "single_module.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scene_feed::vulkan_front
{
using Microsoft::WRL::ComPtr;
using bridge::First;
using bridge::Log;
using live_policy::Seat;

// ---------------------------------------------------------------- the device
class DeviceEdit
{
public:
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    LUID luid{};
    VkDeviceCreateInfo info{};
    std::vector<const char*> extensions;
    std::vector<VkDeviceQueueCreateInfo> queues;
    std::vector<float> priorities;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceFeatures features10{};
    // The game's own feature fields that were off and are on now.
    std::array<VkBool32*, 2> raised{};
    bool inputs = false;            // the input copies' extension and feature are on
    uint32_t family = 0, index = 0;
};
void DeviceEditDeleter::operator()(DeviceEdit* edit) const noexcept { delete edit; }

namespace
{
constexpr const char* kHidden[] = {
    "VK_KHR_present_wait", "VK_KHR_present_wait2", "VK_KHR_present_id", "VK_KHR_present_id2", "VK_NV_low_latency2",
    "VK_KHR_swapchain_maintenance1", "VK_EXT_swapchain_maintenance1", "VK_EXT_full_screen_exclusive", "VK_GOOGLE_display_timing",
    "VK_KHR_shared_presentable_image", "VK_EXT_display_control", "VK_AMD_display_native_hdr", "VK_EXT_present_timing",
    "VK_NV_present_barrier", "VK_KHR_display_swapchain"};
constexpr const char* kEntries[] = {"vkCreateSwapchainKHR", "vkQueuePresentKHR", "vkDestroySwapchainKHR", "vkGetSwapchainImagesKHR",
    "vkAcquireNextImageKHR"};
constexpr uint32_t kAllEntries = (1u << std::size(kEntries)) - 1;
constexpr uint32_t kVersion = VK_API_VERSION_1_2;
constexpr uint32_t kMaxImages = 8;
constexpr VkExternalMemoryHandleTypeFlagBits kTexture = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
constexpr VkExternalSemaphoreHandleTypeFlagBits kFence = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;

std::atomic<uint32_t> gEntries{0};
// The front gave a chain back after a failure: the game's chains stay native for the rest of the session.
std::atomic<bool> gBlocked{false};
std::atomic<bool> gFrontActive{false};
// An input was recorded once: from then on the game's submissions are looked at.
std::atomic<bool> gWatching{false};

template<class T> T* Find(const void* next, VkStructureType type) noexcept
{
    for (unsigned links = 0; next && links < 64; ++links) {
        const auto* const base = static_cast<const VkBaseInStructure*>(next);
        if (base->sType == type) return reinterpret_cast<T*>(const_cast<VkBaseInStructure*>(base));
        next = base->pNext;
    }
    return nullptr;
}

// What a game's surface format is on the DirectX 12 side. An sRGB image's bytes are already encoded for the display, so
// they are carried as they are.
struct Format
{
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
};
bool ChooseFormat(VkFormat format, VkColorSpaceKHR space, Format& out) noexcept
{
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: out.dxgi = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: out.dxgi = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: out.dxgi = DXGI_FORMAT_R10G10B10A2_UNORM; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: out.dxgi = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
    default: return false;
    }
    if (space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) out.space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    else if (space == VK_COLOR_SPACE_HDR10_ST2084_EXT && out.dxgi == DXGI_FORMAT_R10G10B10A2_UNORM)
        out.space = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    else if (space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && out.dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT)
        out.space = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    else return false;
    return true;
}

DeviceEditPtr Native(const char* why, const char* detail = "") noexcept
{
    Log(L"a Vulkan device stays as the game asked: %hs%hs%hs", why, *detail ? " " : "", detail);
    return nullptr;
}

// ---------------------------------------------------------------- the chain
struct Image
{
    ComPtr<ID3D12Resource> resource;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint64_t release = 0;           // the released fence's value once nothing reads it any more
    bool held = false;              // acquired by the game and not presented yet
};

class Front;
// One VkSwapchainKHR of ours: its images and what the game asked of it. The handle is this object's address.
struct Set
{
    std::shared_ptr<DeviceState> device;
    std::shared_ptr<Front> owner;
    VkExtent2D extent{};
    UINT sync = 0;
    bool tearing = false;
    std::vector<Image> images;
    std::mutex mutex;               // the fields below, and every Image's release and held
    uint32_t next = 0;
    bool retired = false;           // replaced by a newer chain, or the front let go
    bool stale = false;             // the game has to make its chain again

    Set() = default;
    Set(const Set&) = delete;
    Set& operator=(const Set&) = delete;
    ~Set()
    {
        for (Image& image : images) {
            if (image.image) device->DestroyImage(device->handle, image.image, nullptr);
            if (image.memory) device->FreeMemory(device->handle, image.memory, nullptr);
        }
    }
    void Retire() noexcept
    {
        std::lock_guard lock(mutex);
        retired = true;
    }
};

class Front final : public std::enable_shared_from_this<Front>, private bridge::Back
{
public:
    ~Front() { Close(); }

    bool Serves(const Request& request) const noexcept
    {
        return !closed_ && device_->handle == request.device && window_ == request.window && seat_ == request.seat;
    }
    HWND Window() const noexcept { return window_; }
    // A window message inside the presentation chain's Present brought the game's code here on the same thread.
    bool InsidePresent() const noexcept { return Presenting() == static_cast<const bridge::Back*>(this); }
    VkDevice Device() const noexcept { return device_ ? device_->handle : VK_NULL_HANDLE; }
    bool Live() noexcept
    {
        std::lock_guard lock(mutex_);
        return live_ != nullptr;
    }

    // The first chain on the window. The caller has claimed the bridge.
    bool Open(const Request& request, std::shared_ptr<DeviceState> device, const Format& format, Set& set, const char*& why)
    {
        std::lock_guard lock(mutex_);
        claimed_ = true;
        device_ = std::move(device);
        window_ = request.window;
        seat_ = request.seat;
        Describe(request, format);

        // DXGI from System32: the game folder may hold another DLL of that name.
        const HMODULE dxgi = single_module::LoadSystemModule(L"dxgi.dll");
        using FactoryFn = HRESULT(WINAPI*)(UINT, REFIID, void**);
        const auto create = dxgi ? reinterpret_cast<FactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
        ComPtr<IDXGIFactory4> factory;
        HRESULT hr = create ? create(0, IID_PPV_ARGS(&factory)) : E_NOINTERFACE;
        if (FAILED(hr) || !factory) return Failed(why, "factory", hr);
        factory_ = factory;
        hr = factory->EnumAdapterByLuid(device_->luid, IID_PPV_ARGS(&adapter_));
        if (FAILED(hr) || !adapter_) return Failed(why, "adapter", hr);
        if (!MakeDevice(device_->luid, why)) return false;

        HANDLE handle = nullptr;
        if (!MakeSharedFence(handle, why)) return false;
        const bool shared = Import(handle, shared_);
        CloseHandle(handle);
        if (!shared) return Failed(why, "shared_semaphore", E_FAIL);
        if (!MakeLists(why)) return false;
        handle = nullptr;
        hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&releasedFence_));
        if (SUCCEEDED(hr)) hr = device12_->CreateSharedHandle(releasedFence_.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
        if (FAILED(hr)) return Failed(why, "released_fence", hr);
        const bool released = Import(handle, releasedSemaphore_);
        CloseHandle(handle);
        if (!released) return Failed(why, "released_semaphore", E_FAIL);

        if (!MakeImages(*request.info, set, why)) return false;
        colour12_ = set.images[0].resource;
        if (device_->inputs) {
            ring_ = std::make_shared<InputRing>(*device_, device12_.Get(), releasedFence_.Get());
            device_->rings.push_back(ring_);
        }
        gFrontActive.store(true, std::memory_order_release);   // the feed attaches from inside the next call
        if (!MakePresentChain(why)) return false;
        live_ = &set;
        Created(request, set, L"created");
        return true;
    }

    // The next chain on the same window: new images, and the presentation chain resized where the size or the format
    // changed.
    bool Replace(const Request& request, const Format& format, Set& set, const char*& why)
    {
        std::lock_guard lock(mutex_);
        if (live_) live_->Retire();
        live_ = nullptr;
        if (!Drain()) return Failed(why, "busy", DXGI_ERROR_WAS_STILL_DRAWING);
        const DXGI_SWAP_CHAIN_DESC1 before = gameDesc_;
        Describe(request, format);
        // The size the game is told (the surface's) and the window's client area can disagree (DPI virtualization): a
        // game that comes back with the size it had is right, and is not sent round again for it.
        clientIgnored_ = before.Width == gameDesc_.Width && before.Height == gameDesc_.Height
            && !ClientIs(gameDesc_.Width, gameDesc_.Height);
        colour12_.Reset();
        scene_ = live::SceneCapture{};
        retired_.clear();
        if (!MakeImages(*request.info, set, why)) return false;
        colour12_ = set.images[0].resource;
        DecideOutput();
        const bool same = before.Width == gameDesc_.Width && before.Height == gameDesc_.Height && presentFormat_ == innerFormat_;
        if (!same) {
            const HRESULT hr = inner_->ResizeBuffers(0, outputWidth_, outputHeight_,
                presentFormat_ == innerFormat_ ? DXGI_FORMAT_UNKNOWN : presentFormat_, innerFlags_);
            if (FAILED(hr)) return Failed(why, "present_resize", hr);
        }
        copyReady_ = InnerMatches();
        if (copyReady_) SettleColour();
        if (!copyReady_) return Failed(why, "present_chain_desc", E_FAIL);
        live_ = &set;
        Created(request, set, same ? L"made again" : L"resized");
        return true;
    }

    // The game destroys a handle of ours. False: the bridge's queue may still read its images, so they are kept.
    bool Forget(Set& set) noexcept
    {
        std::lock_guard lock(mutex_);
        set.Retire();
        if (live_ == &set) live_ = nullptr;
        if (closed_) return drained_;
        const bool idle = Drain();
        if (idle && colour12_)
            for (const Image& image : set.images)
                if (image.resource.Get() == colour12_.Get()) { colour12_.Reset(); break; }
        return idle;
    }

    // Everything undone: the window has no chain of ours, and the bridge can be claimed again.
    void Close() noexcept
    {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        closed_ = true;
        if (live_) live_->Retire();
        live_ = nullptr;
        if (ring_) ring_->Stop();   // the game may still submit what it recorded: the ring stays with the device
        // On a lost device the game's side of the shared fence never arrives. Only then is it raised for it.
        if (lost_ && sharedFence12_ && sharedValue_) sharedFence12_->Signal(sharedValue_);
        drained_ = Drain();
        ReleaseBack();
        if (device_) {
            std::lock_guard queue(device_->queueMutex);
            // Acquires still waiting for the released fence were given values the bridge queue has raised by now.
            if (device_->queue && drained_) device_->QueueWaitIdle(device_->queue);
            if (drained_ || lost_) {
                if (shared_) device_->DestroySemaphore(device_->handle, shared_, nullptr);
                if (releasedSemaphore_) device_->DestroySemaphore(device_->handle, releasedSemaphore_, nullptr);
                for (const Commands& one : commands_)
                    if (one.pool) device_->DestroyCommandPool(device_->handle, one.pool, nullptr);
            }
            commands_.clear();
            shared_ = releasedSemaphore_ = VK_NULL_HANDLE;
        }
        if (drained_) releasedFence_.Reset();
        else (void)releasedFence_.Detach();
        adapter_.Reset();
        factory_.Reset();
        gFrontActive.store(false, std::memory_order_release);
        Withdraw();
        if (claimed_) bridge::Unclaim();
        claimed_ = false;
    }

    VkResult Acquire(Set& set, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) noexcept
    {
        if (!index) return VK_ERROR_INITIALIZATION_FAILED;
        uint32_t taken = 0;
        uint64_t after = 0;
        {
            // Not the front's lock: a present can hold that while it paces, and the next image is free meanwhile.
            std::lock_guard lock(set.mutex);
            if (set.retired || set.stale) return VK_ERROR_OUT_OF_DATE_KHR;
            const uint32_t count = uint32_t(set.images.size());
            uint32_t tried = 0;
            while (tried < count && set.images[(set.next + tried) % count].held) ++tried;
            if (tried == count) return timeout ? VK_TIMEOUT : VK_NOT_READY;
            taken = (set.next + tried) % count;
            set.next = (taken + 1) % count;
            set.images[taken].held = true;
            after = set.images[taken].release;
        }
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const uint64_t binary = 0;
        VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &values};
        if (after) {
            values.waitSemaphoreValueCount = submit.waitSemaphoreCount = 1;
            values.pWaitSemaphoreValues = &after;
            submit.pWaitSemaphores = &releasedSemaphore_;
            submit.pWaitDstStageMask = &stage;
        }
        if (semaphore) {
            values.signalSemaphoreValueCount = submit.signalSemaphoreCount = 1;
            values.pSignalSemaphoreValues = &binary;
            submit.pSignalSemaphores = &semaphore;
        }
        VkResult result = VK_SUCCESS;
        {
            std::lock_guard queue(device_->queueMutex);
            result = device_->QueueSubmit(device_->queue, 1, &submit, fence);
        }
        if (result != VK_SUCCESS) {
            if (result == VK_ERROR_DEVICE_LOST) lost_ = true;
            if (First(bridge::eVulkanAcquire)) Log(L"an acquire's submission failed: %d", int(result));
            std::lock_guard lock(set.mutex);
            set.images[taken].held = false;
            return result;
        }
        *index = taken;
        return VK_SUCCESS;
    }

    VkResult Present(Set& set, VkQueue queue, const VkPresentInfoKHR& info, uint32_t index) noexcept
    {
        std::lock_guard lock(mutex_);
        bool usable = !closed_ && live_ == &set && index < set.images.size() && !Presenting();
        if (usable) {
            std::lock_guard images(set.mutex);
            usable = !set.retired && set.images[index].held;
        }
        // Not to be shown: the present still consumes the game's semaphores.
        if (!usable) {
            const VkResult consumed = Submit(queue, info, VK_NULL_HANDLE, 0);
            return consumed == VK_SUCCESS ? VK_ERROR_OUT_OF_DATE_KHR : consumed;
        }
        Image& image = set.images[index];
        // What the game handed its upscaler for this frame, or what the observer found, complete on this side once the queue
        // passed the shared fence. The find is converted on this queue, in the submission that raises it.
        InputRing::Taken inputs;
        bool handed = ring_ && ring_->Take(info.pWaitSemaphores, info.pWaitSemaphores ? info.waitSemaphoreCount : 0u, inputs);
        vulkan_observer::Present(set.extent.width, set.extent.height, handed && inputs.runtime != 0);
        Commands* converting = nullptr;
        if (handed && !inputs.runtime) {
            converting = Converting(queue);
            handed = converting != nullptr;
        }
        const uint64_t value = sharedValue_ + 1;
        const VkResult submitted = Submit(queue, info, shared_, value, converting ? converting->buffer : VK_NULL_HANDLE);
        if (submitted != VK_SUCCESS) {
            if (ring_) ring_->Release(releasedValue_);
            if (submitted == VK_ERROR_DEVICE_LOST) lost_ = true;
            return Broken(set, L"the present queue's submission", submitted, submitted);
        }
        sharedValue_ = value;

        if (converting) converting->release = releasedValue_ + 1;

        CollectRetired();
        HRESULT result = S_OK;
        colour12_ = image.resource;
        List* const entry = BeginCarry(result);
        if (entry && Carry(*entry, value, result)) {
            // Without either the capture is empty and the feed works from the picture.
            scene_ = !handed ? live::SceneCapture{} : inputs.runtime ? Scene12(inputs) : Observed12(inputs);
            result = PresentInner(set.sync, !set.sync && set.tearing && tearing_ ? UINT(DXGI_PRESENT_ALLOW_TEARING) : 0u);
            presents_.fetch_add(1, std::memory_order_relaxed);
        } else queue_->Wait(sharedFence12_.Get(), value);   // left out: the image is free once the game has drawn it
        // After the feed's own lists, which were submitted inside the present and may read the image too.
        const uint64_t released = releasedValue_ + 1;
        const HRESULT signalled = queue_->Signal(releasedFence_.Get(), released);
        if (SUCCEEDED(signalled)) releasedValue_ = released;
        else if (SUCCEEDED(result)) result = signalled;
        if (ring_) ring_->Release(releasedValue_);
        {
            std::lock_guard images(set.mutex);
            image.release = releasedValue_;
            image.held = false;
        }
        if (FAILED(result)) return Broken(set, L"the presentation chain", int(result), VK_ERROR_OUT_OF_DATE_KHR);
        // The window changed size: the game makes its chain again, as the driver's own chain would ask it to.
        if (!clientIgnored_ && !ClientIs(set.extent.width, set.extent.height)) {
            std::lock_guard images(set.mutex);
            set.stale = true;
            return VK_ERROR_OUT_OF_DATE_KHR;
        }
        return VK_SUCCESS;
    }

    void SetHdrMetadata(const VkHdrMetadataEXT& source) noexcept
    {
        std::lock_guard lock(mutex_);
        if (closed_ || !inner4_) return;
        const auto point = [](const VkXYColorEXT& from, UINT16 (&to)[2]) {
            to[0] = UINT16(std::clamp(from.x, 0.0f, 1.0f) * 50000.0f);
            to[1] = UINT16(std::clamp(from.y, 0.0f, 1.0f) * 50000.0f);
        };
        DXGI_HDR_METADATA_HDR10 hdr{};
        point(source.displayPrimaryRed, hdr.RedPrimary);
        point(source.displayPrimaryGreen, hdr.GreenPrimary);
        point(source.displayPrimaryBlue, hdr.BluePrimary);
        point(source.whitePoint, hdr.WhitePoint);
        hdr.MaxMasteringLuminance = UINT(std::max(source.maxLuminance, 0.0f));
        hdr.MinMasteringLuminance = UINT(std::max(source.minLuminance, 0.0f) * 10000.0f);
        hdr.MaxContentLightLevel = UINT16(std::clamp(source.maxContentLightLevel, 0.0f, 65535.0f));
        hdr.MaxFrameAverageLightLevel = UINT16(std::clamp(source.maxFrameAverageLightLevel, 0.0f, 65535.0f));
        inner4_->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(hdr), &hdr);
    }
    uint64_t Presents() const noexcept { return presents_.load(std::memory_order_relaxed); }
    std::shared_ptr<InputRing> Ring() const noexcept { return ring_; }   // made in Open, before the front is known

private:
    HRESULT Lost() noexcept override
    {
        const HRESULT removed = device12_->GetDeviceRemovedReason();
        if (removed != S_OK && First(bridge::eRemoved)) Log(L"a device was removed: 0x%08X", unsigned(removed));
        return removed;
    }

    // The game's upscaler inputs as the capture a DirectX game's own call makes (live.cpp CaptureOfFg, GameCallLocked).
    static live::SceneCapture Scene12(const InputRing::Taken& taken) noexcept
    {
        const xess_vulkan::DlssInputs& in = taken.inputs;
        live::SceneCapture scene{};
        scene.depth = taken.depth;
        scene.depthRead = DXGI_FORMAT_R32_FLOAT;
        scene.depthWidth = in.renderWidth;
        scene.depthHeight = in.renderHeight;
        scene.depthFresh = true;
        scene.reversedKnown = in.flagsKnown;
        scene.reversed = in.depthInverted;
        scene.depthKey = live_policy::kGameKey | uint64_t(taken.runtime);
        scene.velocity = taken.motion;
        scene.velocityFormat = taken.motionFormat;
        scene.velocityWidth = in.motionWidth;
        scene.velocityHeight = in.motionHeight;
        scene.velocityFresh = true;
        scene.velocityKey = live_policy::kGameKey | (uint64_t(taken.runtime) << 8);
        scene.gameInput = taken.runtime;
        scene.gameScaleX = in.motionScaleX;
        scene.gameScaleY = in.motionScaleY;
        scene.jitterDeclared = true;
        scene.gameJitterX = in.jitterX;
        scene.gameJitterY = in.jitterY;
        scene.gameReset = in.reset;
        return scene;
    }

    // What the observer found, as the DirectX observers hand theirs over (live_types.h).
    static live::SceneCapture Observed12(const InputRing::Taken& taken) noexcept
    {
        live::SceneCapture scene{};
        const InputRing::Found& depth = taken.foundDepth;
        scene.depth = taken.depth;
        scene.depthRead = DXGI_FORMAT_R32_FLOAT;
        scene.depthWidth = depth.width;
        scene.depthHeight = depth.height;
        scene.depthFresh = true;
        scene.reversedKnown = depth.reversedKnown;
        scene.reversed = depth.reversed;
        scene.depthKey = depth.key;
        scene.depthDraws = depth.draws;
        scene.depthTargets = 1;
        scene.jittered = depth.jitter != 0;
        scene.jitterMixed = depth.jitterMixed;
        const live_policy::JitterOffset jitter = vulkan_observer::JitterOf(depth.jitter);
        scene.jitterX = jitter.x;
        scene.jitterY = jitter.y;
        if (taken.motion) {
            const InputRing::Found& motion = taken.foundMotion;
            scene.velocity = taken.motion;
            scene.velocityFormat = taken.motionFormat;
            scene.velocityWidth = motion.width;
            scene.velocityHeight = motion.height;
            scene.velocityFresh = true;
            scene.velocityKey = motion.key;
            scene.velocityDraws = motion.draws;
            scene.velocityCandidates = 1;
        }
        return scene;
    }

    // One command buffer of ours a present, for the queue the game presents on.
    struct Commands
    {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer buffer = VK_NULL_HANDLE;
        uint32_t family = 0;
        uint64_t release = 0;       // free again once the released fence reaches it
    };
    Commands* Converting(VkQueue queue) noexcept
    {
        try {
            uint32_t family = UINT32_MAX;
            {
                std::lock_guard queues(device_->queuesMutex);
                if (const auto found = device_->queues.find(queue); found != device_->queues.end()) family = found->second;
            }
            const uint64_t completed = releasedFence_->GetCompletedValue();
            if (family == UINT32_MAX || completed == UINT64_MAX) return nullptr;
            Commands* free = nullptr;
            for (Commands& one : commands_)
                if (one.release <= completed && (!one.pool || one.family == family)) { free = &one; break; }
            if (!free) {
                if (commands_.size() >= 8) return nullptr;
                commands_.emplace_back();
                free = &commands_.back();
            }
            if (!free->pool) {
                VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                pool.queueFamilyIndex = free->family = family;
                if (device_->CreateCommandPool(device_->handle, &pool, nullptr, &free->pool) != VK_SUCCESS) { free->pool = VK_NULL_HANDLE; return nullptr; }
                VkCommandBufferAllocateInfo buffer{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                buffer.commandPool = free->pool;
                buffer.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                buffer.commandBufferCount = 1;
                if (device_->AllocateCommandBuffers(device_->handle, &buffer, &free->buffer) != VK_SUCCESS) {
                    device_->DestroyCommandPool(device_->handle, free->pool, nullptr);
                    *free = Commands{};
                    return nullptr;
                }
            }
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (device_->BeginCommandBuffer(free->buffer, &begin) != VK_SUCCESS) return nullptr;
            const bool recorded = ring_->Convert(free->buffer);
            return device_->EndCommandBuffer(free->buffer) == VK_SUCCESS && recorded ? free : nullptr;
        } catch (...) { return nullptr; }
    }

    // The game's chain in the terms the DirectX 12 half works in. The images always have the window's size.
    void Describe(const Request& request, const Format& format) noexcept
    {
        const VkSwapchainCreateInfoKHR& info = *request.info;
        gameDesc_ = DXGI_SWAP_CHAIN_DESC1{};
        gameDesc_.Width = info.imageExtent.width;
        gameDesc_.Height = info.imageExtent.height;
        gameDesc_.Format = format.dxgi;
        gameDesc_.SampleDesc.Count = 1;
        gameDesc_.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        gameDesc_.BufferCount = info.minImageCount;
        gameDesc_.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        twin_ = bridge::UnormTwin(format.dxgi);
        outputAtWindow_ = false;
        hdr10Asked_ = request.hdr10;
        gameSpace_ = format.space;
        gameSpaceSet_ = true;
        DecideFormat();
    }
    bool ClientIs(uint32_t width, uint32_t height) const noexcept
    {
        RECT client{};
        // A minimised window has no size of its own.
        if (IsIconic(window_) || !GetClientRect(window_, &client) || client.right <= 0 || client.bottom <= 0) return true;
        return uint32_t(client.right) == width && uint32_t(client.bottom) == height;
    }

    // A DirectX 12 fence as a timeline semaphore of the game's device. The handle stays the caller's.
    bool Import(HANDLE handle, VkSemaphore& semaphore) noexcept
    {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        if (device_->CreateSemaphore(device_->handle, &info, nullptr, &semaphore) != VK_SUCCESS) {
            semaphore = VK_NULL_HANDLE;
            return false;
        }
        VkImportSemaphoreWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
        import.semaphore = semaphore;
        import.handleType = kFence;
        import.handle = handle;
        return device_->ImportSemaphoreWin32HandleKHR(device_->handle, &import) == VK_SUCCESS;
    }

    // The images of a chain: DirectX 12 textures, each opened on the game's device as the image the game asked for.
    bool MakeImages(const VkSwapchainCreateInfoKHR& info, Set& set, const char*& why)
    {
        set.device = device_;
        set.owner = shared_from_this();
        set.extent = info.imageExtent;
        set.sync = info.presentMode == VK_PRESENT_MODE_FIFO_KHR || info.presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? 1u : 0u;
        set.tearing = info.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR;
        set.images.resize(std::clamp<uint32_t>(info.minImageCount, 2u, kMaxImages));

        const bool mutableFormat = (info.flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) != 0;
        VkImageFormatListCreateInfo formats{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        const auto* const listed = Find<const VkImageFormatListCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
        if (listed) {
            formats.viewFormatCount = listed->viewFormatCount;
            formats.pViewFormats = listed->pViewFormats;
        }
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        external.handleTypes = kTexture;
        if (mutableFormat && listed) external.pNext = &formats;
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
        image.flags = mutableFormat ? VkImageCreateFlags(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) : 0u;
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = info.imageFormat;
        image.extent = {info.imageExtent.width, info.imageExtent.height, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = info.imageUsage;
        image.sharingMode = info.imageSharingMode;
        image.queueFamilyIndexCount = info.queueFamilyIndexCount;
        image.pQueueFamilyIndices = info.pQueueFamilyIndices;
        if (!Importable(*device_, image)) return Failed(why, "image_not_importable", E_NOTIMPL);

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = info.imageExtent.width;
        desc.Height = info.imageExtent.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = twin_;
        desc.SampleDesc.Count = 1;
        // Simultaneous access keeps it readable in COMMON on this side whatever the other device wrote last.
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        if (info.imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        for (Image& made : set.images) {
            HRESULT hr = device12_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(&made.resource));
            HANDLE handle = nullptr;
            if (SUCCEEDED(hr)) hr = device12_->CreateSharedHandle(made.resource.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
            if (FAILED(hr)) return Failed(why, "shared_image", hr);
            const VkResult opened = OpenShared(*device_, image, handle, made.image, made.memory);
            CloseHandle(handle);
            if (opened != VK_SUCCESS) {
                Log(L"a shared image could not be opened on the game's Vulkan device: %d (%ux%u format=%d usage=0x%X)", int(opened),
                    info.imageExtent.width, info.imageExtent.height, int(info.imageFormat), unsigned(info.imageUsage));
                return Failed(why, "import_image", E_FAIL);
            }
        }
        return true;
    }

    // The game's present queue, which this call has to itself: its semaphores met, then `signal` raised to `value`
    // (none: only the semaphores are consumed). A semaphore makes everything written before it available.
    VkResult Submit(VkQueue queue, const VkPresentInfoKHR& info, VkSemaphore signal, uint64_t value,
        VkCommandBuffer commands = VK_NULL_HANDLE) noexcept
    {
        try {
            const uint32_t waits = info.pWaitSemaphores ? info.waitSemaphoreCount : 0u;
            if (!waits && !signal) return VK_SUCCESS;
            const std::vector<uint64_t> binary(waits, 0);
            const std::vector<VkPipelineStageFlags> stages(waits, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            values.waitSemaphoreValueCount = waits;
            values.pWaitSemaphoreValues = binary.data();
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &values};
            submit.waitSemaphoreCount = waits;
            submit.pWaitSemaphores = info.pWaitSemaphores;
            submit.pWaitDstStageMask = stages.data();
            submit.commandBufferCount = commands ? 1u : 0u;
            submit.pCommandBuffers = &commands;
            if (signal) {
                values.signalSemaphoreValueCount = submit.signalSemaphoreCount = 1;
                values.pSignalSemaphoreValues = &value;
                submit.pSignalSemaphores = &signal;
            }
            return device_->QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
        } catch (...) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
    }
    // The chain cannot go on: the game is asked to make it again, and gets the driver's own from then on.
    VkResult Broken(Set& set, const wchar_t* step, int code, VkResult answer) noexcept
    {
        gBlocked.store(true, std::memory_order_release);
        {
            std::lock_guard lock(set.mutex);
            set.stale = true;
        }
        if (First(bridge::eVulkanPresent))
            Log(L"%ls failed (0x%08X): the game's Vulkan chain is given back for this session", step, unsigned(code));
        return answer;
    }
    void Created(const Request& request, const Set& set, const wchar_t* what) noexcept
    {
        const VkSwapchainCreateInfoKHR& info = *request.info;
        DXGI_ADAPTER_DESC adapter{};
        adapter_->GetDesc(&adapter);
        Log(L"Vulkan chain %ls: %ux%u images=%u format=%d space=%d usage=0x%X flags=0x%X mode=%d | presentation chain %ux%u format=%u "
            L"hdr10=%d buffers=%u sync=%u tearing=%d | seat=%hs observer=none adapter=%.100ls", what, set.extent.width, set.extent.height,
            uint32_t(set.images.size()), int(info.imageFormat), int(info.imageColorSpace), unsigned(info.imageUsage), unsigned(info.flags),
            int(info.presentMode), outputWidth_, outputHeight_, unsigned(innerFormat_), hdr10_, bridge::kPresentBuffers, set.sync,
            set.tearing && tearing_, live_policy::SeatName(seat_), adapter.Description);
    }

    // The same thread may come back in: a window message inside a present can bring the game's own code here.
    std::recursive_mutex mutex_;
    std::shared_ptr<DeviceState> device_;
    Set* live_ = nullptr;                   // the chain the game renders with (its owner keeps it registered)
    bool claimed_ = false, closed_ = false, drained_ = false, clientIgnored_ = false;
    std::atomic<bool> lost_{false};
    VkSemaphore shared_ = VK_NULL_HANDLE, releasedSemaphore_ = VK_NULL_HANDLE;
    ComPtr<ID3D12Fence> releasedFence_;
    std::shared_ptr<InputRing> ring_;
    std::deque<Commands> commands_;
    uint64_t releasedValue_ = 0;
    std::atomic<uint64_t> presents_{0};
};

// ---------------------------------------------------------------- what exists
std::mutex gMutex;                          // the three below, never held across a call into a front
std::unordered_map<VkDevice, std::shared_ptr<DeviceState>> gDevices;
std::unordered_map<VkSwapchainKHR, std::shared_ptr<Set>> gSets;
std::shared_ptr<Front> gFront;
std::vector<std::shared_ptr<Set>> gKept;    // images the bridge queue may still read: kept rather than freed early
std::mutex gCreation;                       // one chain is made or let go at a time

std::shared_ptr<Set> FindSet(VkSwapchainKHR chain)
{
    std::lock_guard lock(gMutex);
    const auto found = gSets.find(chain);
    return found == gSets.end() ? nullptr : found->second;
}
std::shared_ptr<DeviceState> FindDevice(VkDevice device)
{
    std::lock_guard lock(gMutex);
    const auto found = gDevices.find(device);
    return found == gDevices.end() ? nullptr : found->second;
}
std::shared_ptr<Front> CurrentFront()
{
    std::lock_guard lock(gMutex);
    return gFront;
}
// With gCreation held.
void CloseFront() noexcept
{
    std::shared_ptr<Front> front;
    {
        std::lock_guard lock(gMutex);
        front = std::move(gFront);
        gFront.reset();
    }
    if (front) front->Close();
}
const char* Refused(const Request& request, Format& format) noexcept
{
    const VkSwapchainCreateInfoKHR& info = *request.info;
    if (gBlocked.load(std::memory_order_acquire)) return "given_back";
    if (gEntries.load(std::memory_order_acquire) != kAllEntries) return "entries_not_wrapped";
    if (!request.window || !IsWindow(request.window)) return "window";
    if (request.nativeOnWindow) return "native_chain_on_window";
    if (info.imageArrayLayers != 1) return "layers";
    if (info.flags & ~VkSwapchainCreateFlagsKHR(VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)) return "flags";
    if (!info.imageExtent.width || !info.imageExtent.height) return "extent";
    if (info.presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR && info.presentMode != VK_PRESENT_MODE_MAILBOX_KHR
        && info.presentMode != VK_PRESENT_MODE_FIFO_KHR && info.presentMode != VK_PRESENT_MODE_FIFO_RELAXED_KHR) return "present_mode";
    if (!ChooseFormat(info.imageFormat, info.imageColorSpace, format)) return "format";
    return "";
}
}

// ---------------------------------------------------------------- shared textures
bool Importable(const DeviceState& device, const VkImageCreateInfo& image) noexcept
{
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        device.gipa(device.instance, "vkGetPhysicalDeviceImageFormatProperties2"));
    if (!query) return false;
    VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    external.handleType = kTexture;
    VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &external};
    info.format = image.format;
    info.type = image.imageType;
    info.tiling = image.tiling;
    info.usage = image.usage;
    info.flags = image.flags;
    VkExternalImageFormatProperties shared{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &shared};
    return query(device.physical, &info, &properties) == VK_SUCCESS
        && (shared.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
        && image.extent.width <= properties.imageFormatProperties.maxExtent.width
        && image.extent.height <= properties.imageFormatProperties.maxExtent.height;
}

VkResult OpenShared(const DeviceState& vk, const VkImageCreateInfo& info, HANDLE handle, VkImage& image, VkDeviceMemory& memory) noexcept
{
    VkResult result = vk.CreateImage(vk.handle, &info, nullptr, &image);
    if (result != VK_SUCCESS) { image = VK_NULL_HANDLE; return result; }
    VkMemoryWin32HandlePropertiesKHR properties{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    result = vk.GetMemoryWin32HandlePropertiesKHR(vk.handle, kTexture, handle, &properties);
    if (result != VK_SUCCESS) return result;
    VkMemoryRequirements needed{};
    vk.GetImageMemoryRequirements(vk.handle, image, &needed);
    const uint32_t types = properties.memoryTypeBits & needed.memoryTypeBits;
    unsigned long type = 0;
    if (!_BitScanForward(&type, types)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = image;
    VkImportMemoryWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dedicated};
    import.handleType = kTexture;
    import.handle = handle;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
    allocate.allocationSize = needed.size;
    allocate.memoryTypeIndex = type;
    result = vk.AllocateMemory(vk.handle, &allocate, nullptr, &memory);
    if (result != VK_SUCCESS) { memory = VK_NULL_HANDLE; return result; }
    return vk.BindImageMemory(vk.handle, image, memory, 0);
}

// ---------------------------------------------------------------- instance and device
const VkInstanceCreateInfo* PrepareInstance(const VkInstanceCreateInfo* info, PFN_vkGetInstanceProcAddr loader,
    InstanceEdit& storage) noexcept
{
    if (!info || !loader) return info;
    const auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(loader(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    uint32_t offered = VK_API_VERSION_1_0;
    if (!version || version(&offered) != VK_SUCCESS || offered < kVersion) return info;
    const uint32_t asked = info->pApplicationInfo && info->pApplicationInfo->apiVersion ? info->pApplicationInfo->apiVersion
                                                                                        : VK_API_VERSION_1_0;
    if (asked >= kVersion) return info;
    storage.info = *info;
    if (info->pApplicationInfo) storage.application = *info->pApplicationInfo;
    else storage.application = VkApplicationInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    storage.application.apiVersion = kVersion;
    storage.info.pApplicationInfo = &storage.application;
    Log(L"the game's Vulkan instance asks for %u.%u and gets 1.2", VK_VERSION_MAJOR(asked), VK_VERSION_MINOR(asked));
    return &storage.info;
}

bool HiddenExtension(const char* name) noexcept
{
    return name && std::any_of(std::begin(kHidden), std::end(kHidden), [&](const char* hidden) { return !strcmp(hidden, name); });
}

DeviceEditPtr PrepareDevice(VkInstance instance, uint32_t instanceVersion, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice physical,
    const VkDeviceCreateInfo* info) noexcept
{
    if (!instance || !gipa || !physical || !info) return nullptr;
    try {
        if (instanceVersion < kVersion) return Native("instance_version");
        const auto properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(instance, "vkGetPhysicalDeviceProperties2"));
        const auto features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(instance, "vkGetPhysicalDeviceFeatures2"));
        const auto families2 = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        const auto extensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
            gipa(instance, "vkEnumerateDeviceExtensionProperties"));
        if (!properties2 || !features2 || !families2 || !extensions) return Native("instance_functions");

        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        properties2(physical, &properties);
        if (properties.properties.apiVersion < kVersion) return Native("device_version");
        if (!id.deviceLUIDValid) return Native("device_luid");
        VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &timeline};
        features2(physical, &features);
        if (!timeline.timelineSemaphore) return Native("timeline_semaphore");

        const auto enabled = [&](const char* name) {
            for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
                if (info->ppEnabledExtensionNames[i] && !strcmp(info->ppEnabledExtensionNames[i], name)) return true;
            return false;
        };
        // A device that shows nothing (a video or compute device) is not the game's renderer.
        if (!enabled(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) return nullptr;
        for (const char* hidden : kHidden)
            if (enabled(hidden)) return Native("extension", hidden);

        auto edit = DeviceEditPtr(new DeviceEdit);
        edit->instance = instance;
        edit->physical = physical;
        edit->gipa = gipa;
        static_assert(sizeof(edit->luid) == VK_LUID_SIZE);
        std::memcpy(&edit->luid, id.deviceLUID, sizeof(edit->luid));
        uint32_t count = 0;
        extensions(physical, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> offered(count);
        extensions(physical, nullptr, &count, offered.data());
        edit->extensions.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
        for (const char* needed : {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME}) {
            if (enabled(needed)) continue;
            if (std::none_of(offered.begin(), offered.end(), [&](const auto& has) { return !strcmp(has.extensionName, needed); }))
                return Native("not_offered", needed);
            edit->extensions.push_back(needed);
        }

        // For the copies of the game's upscaler inputs (vulkan_input_ring.h); without them the chain is made all the same.
        const bool push = enabled(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
        const bool pushOffered = push || std::any_of(offered.begin(), offered.end(), [](const auto& has) {
            return !strcmp(has.extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME); });
        edit->inputs = pushOffered && features.features.shaderStorageImageExtendedFormats;
        if (edit->inputs && !push) edit->extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);

        // One queue more, for the acquires: of a family the game leaves unused where there is one, otherwise beside the
        // game's own. A semaphore belongs to no family, so any that does work will do.
        families2(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        families2(physical, &count, families.data());
        std::vector<uint32_t> used(count, 0);
        edit->queues.assign(info->pQueueCreateInfos, info->pQueueCreateInfos + info->queueCreateInfoCount);
        for (const VkDeviceQueueCreateInfo& queue : edit->queues)
            if (queue.queueFamilyIndex < count) used[queue.queueFamilyIndex] += queue.queueCount;
        constexpr VkQueueFlags kWorks = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        bool placed = false;
        for (uint32_t family = 0; family < count && !placed; ++family) {
            if (used[family] || !families[family].queueCount || !(families[family].queueFlags & kWorks)) continue;
            edit->priorities.assign(1, 1.0f);
            VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queue.queueFamilyIndex = edit->family = family;
            queue.queueCount = 1;
            queue.pQueuePriorities = edit->priorities.data();
            edit->queues.push_back(queue);
            placed = true;
        }
        for (VkDeviceQueueCreateInfo& queue : edit->queues) {
            if (placed) break;
            const uint32_t family = queue.queueFamilyIndex;
            if (queue.flags || family >= count || used[family] >= families[family].queueCount) continue;
            edit->priorities.assign(queue.pQueuePriorities, queue.pQueuePriorities + queue.queueCount);
            edit->priorities.push_back(1.0f);
            edit->family = family;
            edit->index = queue.queueCount++;
            queue.pQueuePriorities = edit->priorities.data();
            placed = true;
        }
        if (!placed) return Native("no_queue_left");

        edit->info = *info;
        edit->info.enabledExtensionCount = uint32_t(edit->extensions.size());
        edit->info.ppEnabledExtensionNames = edit->extensions.data();
        edit->info.queueCreateInfoCount = uint32_t(edit->queues.size());
        edit->info.pQueueCreateInfos = edit->queues.data();
        // The feature is set in the structure the game passes it in, since a device may be given it only once.
        VkBool32* own = nullptr;
        if (auto* const all = Find<VkPhysicalDeviceVulkan12Features>(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES))
            own = &all->timelineSemaphore;
        else if (auto* const one = Find<VkPhysicalDeviceTimelineSemaphoreFeatures>(info->pNext,
                     VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES))
            own = &one->timelineSemaphore;
        if (!own) {
            edit->timeline.timelineSemaphore = VK_TRUE;
            edit->timeline.pNext = const_cast<void*>(info->pNext);
            edit->info.pNext = &edit->timeline;
        } else if (!*own) {
            *own = VK_TRUE;
            edit->raised[0] = own;
        }
        if (edit->inputs) {
            if (auto* const core = Find<VkPhysicalDeviceFeatures2>(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)) {
                VkBool32& formats = core->features.shaderStorageImageExtendedFormats;
                if (!formats) edit->raised[1] = &formats;
                formats = VK_TRUE;
            } else {
                if (info->pEnabledFeatures) edit->features10 = *info->pEnabledFeatures;
                edit->features10.shaderStorageImageExtendedFormats = VK_TRUE;
                edit->info.pEnabledFeatures = &edit->features10;
            }
        }
        return edit;
    } catch (...) { return Native("exception"); }
}

const VkDeviceCreateInfo* EditedInfo(const DeviceEdit* edit, const VkDeviceCreateInfo* original) noexcept
{
    return edit ? &edit->info : original;
}

void DeviceCreationFailed(DeviceEdit* edit) noexcept
{
    if (!edit) return;
    for (VkBool32*& raised : edit->raised) {
        if (raised) *raised = VK_FALSE;
        raised = nullptr;
    }
}

void DeviceCreated(DeviceEditPtr edit, VkDevice device) noexcept
{
    if (!edit || !device) return;
    try {
        const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(edit->gipa(edit->instance, "vkGetDeviceProcAddr"));
        if (!gdpa) return;
        auto state = std::make_shared<DeviceState>();
        state->handle = device;
        state->instance = edit->instance;
        state->physical = edit->physical;
        state->gipa = edit->gipa;
        state->luid = edit->luid;
        const char* missing = nullptr;
#define MFG_VK_LOAD(name) \
        state->name = reinterpret_cast<PFN_vk##name>(gdpa(device, "vk" #name)); \
        if (!state->name && !missing) missing = "vk" #name;
        MFG_VK_FRONT_FUNCTIONS(MFG_VK_LOAD)
#undef MFG_VK_LOAD
        if (missing) { Native("device_function", missing); return; }
        state->inputs = edit->inputs;
#define MFG_VK_LOAD(name) \
        state->name = reinterpret_cast<PFN_vk##name>(gdpa(device, "vk" #name)); \
        if (!state->name) state->inputs = false;
        MFG_VK_INPUT_FUNCTIONS(MFG_VK_LOAD)
#undef MFG_VK_LOAD
        state->observes = state->inputs;
#define MFG_VK_LOAD(name) \
        state->name = reinterpret_cast<PFN_vk##name>(gdpa(device, "vk" #name)); \
        if (!state->name) state->observes = false;
        MFG_VK_OBSERVER_FUNCTIONS(MFG_VK_LOAD)
#undef MFG_VK_LOAD
        const auto memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(edit->gipa(edit->instance, "vkGetPhysicalDeviceMemoryProperties"));
        if (memory) memory(edit->physical, &state->memory);
        else state->observes = false;
        for (const VkDeviceQueueCreateInfo& queue : edit->queues)
            if (std::find(state->families.begin(), state->families.end(), queue.queueFamilyIndex) == state->families.end())
                state->families.push_back(queue.queueFamilyIndex);
        state->GetDeviceQueue(device, edit->family, edit->index, &state->queue);
        if (!state->queue) { Native("queue"); return; }
        Log(L"a Vulkan device is ready for the DirectX 12 presentation chain (queue family %u, index %u, upscaler inputs %ls)",
            edit->family, edit->index, state->inputs ? L"can be read" : L"cannot be read");
        std::lock_guard lock(gMutex);
        if (gDevices.size() < 16) gDevices[device] = std::move(state);
    } catch (...) {}
}

bool DeviceReady() noexcept
{
    try {
        std::lock_guard lock(gMutex);
        return !gDevices.empty();
    } catch (...) { return false; }
}

void QueueSeen(VkDevice device, uint32_t family, VkQueue queue) noexcept
{
    try {
        const auto state = queue ? FindDevice(device) : nullptr;
        if (!state) return;
        std::lock_guard lock(state->queuesMutex);
        state->queues[queue] = family;
    } catch (...) {}
}
bool CanObserve(VkDevice device) noexcept
{
    try {
        const auto state = FindDevice(device);
        return state && state->observes;
    } catch (...) { return false; }
}

void DeviceDestroying(VkDevice device) noexcept
{
    vulkan_observer::Close(device);
    try {
        std::lock_guard creation(gCreation);
        if (const auto front = CurrentFront(); front && front->Device() == device) CloseFront();
        std::vector<std::shared_ptr<Set>> gone;
        std::shared_ptr<DeviceState> state;
        {
            std::lock_guard lock(gMutex);
            for (auto at = gSets.begin(); at != gSets.end();) {
                if (at->second->device->handle == device) { gone.push_back(std::move(at->second)); at = gSets.erase(at); }
                else ++at;
            }
            for (auto at = gKept.begin(); at != gKept.end();) {
                if ((*at)->device->handle == device) { gone.push_back(std::move(*at)); at = gKept.erase(at); }
                else ++at;
            }
            if (const auto found = gDevices.find(device); found != gDevices.end()) {
                state = std::move(found->second);
                gDevices.erase(found);
            }
        }
        gone.clear();   // their images go while the device is still there
        if (state) state->rings.clear();   // and so do the textures of the input copies
    } catch (...) {}
}

void SurfaceDestroyed(HWND window) noexcept
{
    try {
        std::lock_guard creation(gCreation);
        // A surface goes after its chains, so only a front between two chains is let go here.
        if (const auto front = CurrentFront(); front && front->Window() == window && !front->Live()) CloseFront();
    } catch (...) {}
}

QueueHold HoldQueue(VkDevice device) noexcept
{
    QueueHold hold;
    try {
        hold.device = FindDevice(device);
        if (hold.device) hold.lock = std::unique_lock(hold.device->queueMutex);
    } catch (...) {}
    return hold;
}

void EntryWrapped(const char* name) noexcept
{
    for (size_t i = 0; name && i < std::size(kEntries); ++i)
        if (!strcmp(name, kEntries[i])) gEntries.fetch_or(1u << i, std::memory_order_acq_rel);
}

// ---------------------------------------------------------------- the chain
bool Create(const Request& request, VkSwapchainKHR* chain, const char*& why) noexcept
{
    why = "arguments";
    if (!chain || !request.info || !request.device) return false;
    try {
        std::lock_guard creation(gCreation);
        Format format;
        why = Refused(request, format);
        auto device = FindDevice(request.device);
        if (!*why && !device) why = "device_not_prepared";
        if (*why) return false;
        // The game's old handle has to be ours: the driver's own chain would still be on the window.
        if (request.info->oldSwapchain && !FindSet(request.info->oldSwapchain)) { why = "native_old_chain"; return false; }

        auto front = CurrentFront();
        if (front && front->InsidePresent()) { why = "inside_present"; return false; }
        if (front && !front->Serves(request)) {
            if (front->Live() && front->Window() != request.window) { why = "second_window"; return false; }
            CloseFront();
            front.reset();
        }
        auto set = std::make_shared<Set>();
        bool made = false;
        const bool first = !front;
        if (first) {
            front = std::make_shared<Front>();
            if (!bridge::Claim()) { why = "second_bridge"; return false; }
            made = front->Open(request, std::move(device), format, *set, why);
        } else made = front->Replace(request, format, *set, why);
        if (!made) {
            // Drains before the images go.
            front->Close();
            if (!first) {
                std::lock_guard lock(gMutex);
                gFront.reset();
            }
            return false;
        }
        const auto handle = reinterpret_cast<VkSwapchainKHR>(set.get());
        std::lock_guard lock(gMutex);
        gFront = std::move(front);
        gSets[handle] = std::move(set);
        *chain = handle;
        why = "";
        return true;
    } catch (...) {
        why = "exception";
        return false;
    }
}

bool GiveBack(HWND window, VkSwapchainKHR old) noexcept
{
    try {
        std::lock_guard creation(gCreation);
        if (const auto front = CurrentFront(); front && front->Window() == window && !front->InsidePresent()) CloseFront();
        return old && FindSet(old);
    } catch (...) { return false; }
}

std::atomic<void (*)(char*, size_t) noexcept> gRemote{nullptr};
void RemoteActive(void (*describe)(char* text, size_t count) noexcept) noexcept { gRemote.store(describe, std::memory_order_release); }
bool Active() noexcept { return gFrontActive.load(std::memory_order_acquire) || gRemote.load(std::memory_order_acquire); }

// ---------------------------------------------------------------- the game's upscaler inputs
namespace
{
std::shared_ptr<InputRing> CurrentRing()
{
    std::lock_guard lock(gMutex);
    // An evaluation names only its command buffer: with a second prepared device it could be that one's.
    return gFront && gDevices.size() == 1 ? gFront->Ring() : nullptr;
}
// The observer's finds are the device's it follows, whatever other devices the game has (DXVK makes one for every
// Direct3D device, and some games keep a second).
std::shared_ptr<InputRing> ObservedRing()
{
    std::lock_guard lock(gMutex);
    return gFront && vulkan_observer::Follows(gFront->Device()) ? gFront->Ring() : nullptr;
}
// For a submission: not one on another device's queue, whose semaphores may have the same handles.
std::shared_ptr<InputRing> QueueRing(VkQueue queue)
{
    std::lock_guard lock(gMutex);
    if (!gFront) return nullptr;
    if (gDevices.size() > 1)
        for (const auto& [handle, state] : gDevices) {
            if (handle == gFront->Device()) continue;
            std::lock_guard queues(state->queuesMutex);
            if (state->queues.contains(queue)) return nullptr;
        }
    return gFront->Ring();
}
// Command buffers are pointers, no two devices' the same: the ring looks for its own.
std::shared_ptr<InputRing> AnyRing()
{
    std::lock_guard lock(gMutex);
    return gFront ? gFront->Ring() : nullptr;
}
}

bool TakesInputs() noexcept
{
    if (!Active()) return false;
    try {
        const auto ring = CurrentRing();
        return ring && ring->Recording();
    } catch (...) { return false; }
}
bool RecordInputs(VkCommandBuffer command, const xess_vulkan::DlssInputs& inputs, uint32_t runtime) noexcept
{
    try {
        const auto ring = CurrentRing();
        if (!ring || !ring->Record(command, inputs, runtime)) return false;
        gWatching.store(true, std::memory_order_release);
        return true;
    } catch (...) { return false; }
}
bool WatchesSubmits() noexcept { return gWatching.load(std::memory_order_acquire); }
bool RecordFound(VkCommandBuffer command, const InputRing::Found& found) noexcept
{
    try {
        const auto ring = ObservedRing();
        if (!ring || !ring->RecordFound(command, found)) return false;
        gWatching.store(true, std::memory_order_release);
        return true;
    } catch (...) { return false; }
}
void CommandBegun(VkCommandBuffer command) noexcept
{
    if (!WatchesSubmits()) return;
    try {
        if (const auto ring = AnyRing()) ring->Begun(command);
    } catch (...) {}
}
void Submitting(VkQueue queue, const VkCommandBuffer* commands, uint32_t count, const VkSemaphore* signals, uint32_t signalCount) noexcept
{
    try {
        if (const auto ring = QueueRing(queue)) ring->Submitting(commands, count, signals, signalCount);
    } catch (...) {}
}
void Executing(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept
{
    try {
        if (const auto ring = AnyRing()) ring->Executing(primary, secondaries, count);
    } catch (...) {}
}

void Describe(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    if (const auto remote = gRemote.load(std::memory_order_acquire)) { remote(text, count); return; }
    try {
        const auto front = CurrentFront();
        if (front) {
            char inputs[240] = "inputs unavailable";
            if (const auto ring = front->Ring()) ring->Describe(inputs, sizeof(inputs));
            char observer[200]{};
            vulkan_observer::Describe(observer, sizeof(observer));
            snprintf(text, count, "vulkan presents=%llu wait=timeline %s %s", static_cast<unsigned long long>(front->Presents()), observer, inputs);
        }
        else snprintf(text, count, "vulkan none");
    } catch (...) { text[0] = '\0'; }
}

bool Destroy(VkDevice, VkSwapchainKHR chain) noexcept
{
    if (!chain) return false;
    try {
        std::lock_guard creation(gCreation);
        std::shared_ptr<Set> set;
        {
            std::lock_guard lock(gMutex);
            const auto found = gSets.find(chain);
            if (found == gSets.end()) return false;
            set = std::move(found->second);
            gSets.erase(found);
        }
        if (set->owner->Forget(*set)) return true;
        Log(L"a Vulkan chain's images are kept: the bridge queue may still read them");
        std::lock_guard lock(gMutex);
        gKept.push_back(std::move(set));
        return true;
    } catch (...) { return true; }
}

bool GetImages(VkSwapchainKHR chain, uint32_t* count, VkImage* images, VkResult& result) noexcept
{
    try {
        const auto set = FindSet(chain);
        if (!set) return false;
        if (!count) { result = VK_ERROR_INITIALIZATION_FAILED; return true; }
        const uint32_t has = uint32_t(set->images.size());
        if (!images) { *count = has; result = VK_SUCCESS; return true; }
        const uint32_t given = std::min(*count, has);
        for (uint32_t i = 0; i < given; ++i) images[i] = set->images[i].image;
        vulkan_observer::BackImages(images, given);
        *count = given;
        result = given < has ? VK_INCOMPLETE : VK_SUCCESS;
        return true;
    } catch (...) { return false; }
}

bool Acquire(VkSwapchainKHR chain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index, VkResult& result) noexcept
{
    try {
        const auto set = FindSet(chain);
        if (!set) return false;
        result = set->owner->Acquire(*set, timeout, semaphore, fence, index);
        return true;
    } catch (...) { return false; }
}

bool Present(VkQueue queue, const VkPresentInfoKHR* info, VkResult& result) noexcept
{
    if (!info || !info->swapchainCount || !info->pSwapchains || !info->pImageIndices) return false;
    try {
        std::shared_ptr<Set> set;
        uint32_t at = 0;
        for (; at < info->swapchainCount && !set; ++at) set = FindSet(info->pSwapchains[at]);
        if (!set) return false;
        --at;
        // A present of several chains at once must not reach the driver with a handle of ours, nor show half of it.
        const uint32_t index = info->swapchainCount == 1 ? info->pImageIndices[at] : UINT32_MAX;
        result = set->owner->Present(*set, queue, *info, index);
        if (info->swapchainCount != 1) gBlocked.store(true, std::memory_order_release);
        if (info->pResults) std::fill_n(info->pResults, info->swapchainCount, result);
        return true;
    } catch (...) {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        return true;
    }
}

bool SetHdrMetadata(VkSwapchainKHR chain, const VkHdrMetadataEXT& metadata) noexcept
{
    try {
        const auto set = FindSet(chain);
        if (!set) return false;
        set->owner->SetHdrMetadata(metadata);
        return true;
    } catch (...) { return false; }
}
}
