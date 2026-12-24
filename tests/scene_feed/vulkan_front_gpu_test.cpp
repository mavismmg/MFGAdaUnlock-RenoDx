// SceneFeed live: the Vulkan front (vulkan_front.h) between a real Vulkan device and a real DirectX 12 device on the
// same graphics card, so the shared images, the shared fences and the handover really run. Everything outside
// vulkan_front.cpp and bridge_back.cpp is a stub here: the presentation chain is a plain one, and there is no seat.
//
// V1.8.1's upscaler inputs: a depth and a vector image the game would hand its own upscaler are given to
// vulkan_front::RecordInputs on the frame's command buffer, and what bridge::Capture answers inside the present is read
// back and compared value for value: with frames that overlap, a second smaller view, a part of a larger image, a
// secondary command buffer, and a frame without any.
//
// A game's frame: an image acquired, four coloured quarters copied into it, presented without a CPU wait for the copy.
// The presentation chain's buffer is read back on the bridge's queue from inside its Present and compared byte for byte.
// Then the ways a game comes by its next chain: destroyed and made again (DXVK), replaced through oldSwapchain, a
// window that changed size, a chain the front does not take, and the end of the device.
//
// Exit codes: 0 passed, 77 skipped (no Vulkan device that shares with DirectX 12), 1 failed.
#include "scene_feed/vulkan_front.h"
#include "scene_feed/vulkan_observer.h"
#include "scene_feed/live_bridge.h"
#include "scene_feed/live_host.h"
#include "scene_feed/seat_dlssg.h"
#include "single_module.h"
#include "game_inputs/game_inputs_policy.h"
#include "xess/vulkan/vk_host.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace front = scene_feed::vulkan_front;
namespace bridge = scene_feed::bridge;

namespace
{
int gFailures = 0;
bool Check(bool passed, const char* what)
{
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    if (!passed) ++gFailures;
    return passed;
}

// ---------------------------------------------------------------- the presentation chain, read inside its Present
int gChainsMade = 0;
IDXGISwapChain3* gPresentChain = nullptr;   // not a reference: the front owns it
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFn gPresent = nullptr;
std::vector<uint8_t> gShown;
UINT gShownWidth = 0, gShownHeight = 0;
DXGI_FORMAT gShownFormat = DXGI_FORMAT_UNKNOWN;
int gPresents = 0;

bool ReadTexture(ID3D12Resource* buffer, D3D12_RESOURCE_STATES state, UINT texelBytes, std::vector<uint8_t>& out, UINT& width, UINT& height, DXGI_FORMAT& format)
{
    ID3D12Device* const device = bridge::Device();
    ID3D12CommandQueue* const queue = bridge::Queue();
    if (!device || !queue) return false;
    const D3D12_RESOURCE_DESC desc = buffer->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC plain{};
    plain.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    plain.Width = bytes;
    plain.Height = plain.DepthOrArraySize = plain.MipLevels = 1;
    plain.SampleDesc.Count = 1;
    plain.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition.pResource = buffer;
    barrier.Transition.StateBefore = state;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = buffer;
    to.pResource = readback.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool done = event && SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event))
        && WaitForSingleObject(event, 10000) == WAIT_OBJECT_0;
    if (event) CloseHandle(event);
    if (!done) return false;
    uint8_t* mapped = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
    width = UINT(desc.Width);
    height = desc.Height;
    format = desc.Format;
    out.resize(size_t(width) * height * texelBytes);
    for (UINT y = 0; y < height; ++y)
        std::memcpy(out.data() + size_t(y) * width * texelBytes, mapped + size_t(y) * footprint.Footprint.RowPitch, size_t(width) * texelBytes);
    readback->Unmap(0, nullptr);
    return true;
}
// What the feed was handed at the last present.
scene_feed::live::SceneCapture gCaptured{};
std::vector<uint8_t> gDepth, gMotion;
UINT gDepthWidth = 0, gDepthHeight = 0, gMotionWidth = 0, gMotionHeight = 0;   // of the textures; the capture says which part
DXGI_FORMAT gMotionFormat = DXGI_FORMAT_UNKNOWN;
HRESULT STDMETHODCALLTYPE ReadingPresent(IDXGISwapChain* chain, UINT sync, UINT flags)
{
    gShown.clear();
    ComPtr<ID3D12Resource> buffer;
    if (gPresentChain && SUCCEEDED(gPresentChain->GetBuffer(gPresentChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))))
        ReadTexture(buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, 4, gShown, gShownWidth, gShownHeight, gShownFormat);
    gCaptured = {};
    gDepth.clear();
    gMotion.clear();
    if (bridge::Capture(gCaptured) && gCaptured.depth && gCaptured.velocity) {
        DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
        ReadTexture(gCaptured.depth, D3D12_RESOURCE_STATE_COMMON, 4, gDepth, gDepthWidth, gDepthHeight, depthFormat);
        ReadTexture(gCaptured.velocity, D3D12_RESOURCE_STATE_COMMON, gCaptured.velocityFormat == DXGI_FORMAT_R32G32_FLOAT ? 8 : 4, gMotion, gMotionWidth,
            gMotionHeight, gMotionFormat);
    }
    ++gPresents;
    return gPresent(chain, sync, flags);
}
}

// ---------------------------------------------------------------- stubs for everything outside the front and the back
namespace single_module
{
void Log(const wchar_t* text) noexcept { std::printf("%ls\n", text); }
HMODULE LoadSystemModule(const wchar_t* name) noexcept { return LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); }
}
namespace scene_feed::live_host
{
HRESULT CreatePresentChain(IDXGIFactory2* factory, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain1** chain) noexcept
{
    const HRESULT hr = factory->CreateSwapChainForHwnd(queue, window, &desc, fullscreen, nullptr, chain);
    if (FAILED(hr)) return hr;
    ++gChainsMade;
    ComPtr<IDXGISwapChain3> version3;
    (*chain)->QueryInterface(IID_PPV_ARGS(&version3));
    gPresentChain = version3.Get();
    // This object's Present reads its buffer first: its table is copied, with that one entry ours.
    static std::array<void*, 96> table;
    void*** const object = reinterpret_cast<void***>(*chain);
    std::memcpy(table.data(), *object, sizeof(table));   // IDXGISwapChain4's 41 methods, and DXGI's own after them
    gPresent = reinterpret_cast<PresentFn>(table[8]);
    table[8] = reinterpret_cast<void*>(&ReadingPresent);
    *object = table.data();
    return hr;
}
}
namespace scene_feed::seat_dlssg
{
bool Start(ID3D12Device*, bool, const char*& why) noexcept { why = "test_stub"; return false; }
bool Started() noexcept { return false; }
ID3D12Device* Device() noexcept { return nullptr; }
HRESULT CreateQueue(const D3D12_COMMAND_QUEUE_DESC&, ID3D12CommandQueue** native) noexcept { if (native) *native = nullptr; return E_NOTIMPL; }
}

namespace
{
// ---------------------------------------------------------------- the game
#define GAME_INSTANCE_FUNCTIONS(X) \
    X(EnumeratePhysicalDevices) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceWin32PresentationSupportKHR) X(CreateDevice) X(GetDeviceProcAddr) X(DestroyInstance)
#define GAME_DEVICE_FUNCTIONS(X) \
    X(QueueWaitIdle) X(GetDeviceQueue) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(CreateSemaphore) X(DestroySemaphore) X(CreateFence) X(DestroyFence) X(WaitForFences) \
    X(ResetFences) X(QueueSubmit) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) \
    X(BindBufferMemory) X(MapMemory) X(DeviceWaitIdle) X(DestroyDevice) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) \
    X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CmdExecuteCommands)
#define GAME_FIELD(name) PFN_vk##name name = nullptr;
struct Game
{
    GAME_INSTANCE_FUNCTIONS(GAME_FIELD)
    GAME_DEVICE_FUNCTIONS(GAME_FIELD)
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    static constexpr uint32_t kFrames = 3;
    static constexpr VkDeviceSize kStaging = 1920 * 1080 * 4;   // a frame, and its inputs after it
    struct Frame
    {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE, drawn = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint8_t* pixels = nullptr;
        VkCommandBuffer secondary = VK_NULL_HANDLE;
        // What the game's upscaler reads: depth, and vectors in two formats.
        std::array<VkImage, 3> inputs{};
        std::array<VkDeviceMemory, 3> inputMemory{};
        std::array<VkImageView, 3> inputViews{};
    };
    std::array<Frame, kFrames> frames{};
    uint32_t frame = 0;
};
Game g;
constexpr uint32_t kInputWidth = 320, kInputHeight = 180;
constexpr VkFormat kInputFormats[3] = {VK_FORMAT_D32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R16G16_SFLOAT};
// Values no two neighbours or frames share, each exact in the formats used.
float DepthAt(uint32_t x, uint32_t y, uint32_t seed) { return float((x + y * 7 + seed * 131) % 1024) / 1024.0f; }
float MotionAt(uint32_t x, uint32_t y, uint32_t seed, bool vertical)
{
    return vertical ? float(y % 64) * 0.25f - float(seed % 8) : float(x % 128) * 0.5f - 16.0f + float(seed % 8);
}
uint16_t Half(float value)
{
    if (value == 0.0f) return 0;
    uint32_t bits = 0;
    std::memcpy(&bits, &value, 4);
    return uint16_t((bits >> 16 & 0x8000) | ((((bits >> 23) & 0xff) - 112) << 10) | (bits >> 13 & 0x3ff));
}
#define GAME_TRY(expression) if (const VkResult r = (expression); r != VK_SUCCESS) { std::printf("%s = %d\n", #expression, int(r)); return false; }

bool MakeInstance()
{
    const HMODULE loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loader) return false;
    g.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
    const auto create = g.gipa ? reinterpret_cast<PFN_vkCreateInstance>(g.gipa(nullptr, "vkCreateInstance")) : nullptr;
    if (!create) return false;
    // A game that asks for Vulkan 1.0: the front raises it.
    const VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "front test", 1, nullptr, 0, VK_API_VERSION_1_0};
    const char* const extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &application;
    info.enabledExtensionCount = 2;
    info.ppEnabledExtensionNames = extensions;
    front::InstanceEdit edit;
    const VkInstanceCreateInfo* const used = front::PrepareInstance(&info, g.gipa, edit);
    Check(used->pApplicationInfo->apiVersion == VK_API_VERSION_1_2 && application.apiVersion == VK_API_VERSION_1_0,
        "an instance that asks for 1.0 is made with 1.2, the game's own structure untouched");
    GAME_TRY(create(used, nullptr, &g.instance));
#define GAME_LOAD(name) if (!(g.name = reinterpret_cast<PFN_vk##name>(g.gipa(g.instance, "vk" #name)))) return false;
    GAME_INSTANCE_FUNCTIONS(GAME_LOAD)
#undef GAME_LOAD
    return true;
}
bool MakeDevice()
{
    uint32_t count = 0;
    GAME_TRY(g.EnumeratePhysicalDevices(g.instance, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count);
    GAME_TRY(g.EnumeratePhysicalDevices(g.instance, &count, devices.data()));
    for (const VkPhysicalDevice physical : devices) {
        VkPhysicalDeviceProperties properties{};
        g.GetPhysicalDeviceProperties(physical, &properties);
        if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) continue;
        g.GetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        g.GetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        uint32_t family = 0;
        while (family < count && !((families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) && g.GetPhysicalDeviceWin32PresentationSupportKHR(physical, family)))
            ++family;
        if (family == count) continue;
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue.queueFamilyIndex = family;
        queue.queueCount = 1;
        queue.pQueuePriorities = &priority;
        const char* const extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, "VK_KHR_present_wait"};
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queue;
        info.ppEnabledExtensionNames = extensions;
        info.enabledExtensionCount = 2;
        Check(!front::PrepareDevice(g.instance, VK_API_VERSION_1_2, g.gipa, physical, &info),
            "a device with an extension the front does not answer stays native");
        info.enabledExtensionCount = 1;
        auto edit = front::PrepareDevice(g.instance, VK_API_VERSION_1_2, g.gipa, physical, &info);
        if (!edit) continue;
        std::printf("graphics card: %s\n", properties.deviceName);
        GAME_TRY(g.CreateDevice(physical, front::EditedInfo(edit.get(), &info), nullptr, &g.device));
        front::DeviceCreated(std::move(edit), g.device);
        Check(front::CanObserve(g.device), "the observer has what it needs");
        scene_feed::vulkan_observer::Open(g.device);
        g.physical = physical;
        g.family = family;
        break;
    }
    if (!g.device) return false;
#define GAME_LOAD(name) if (!(g.name = reinterpret_cast<PFN_vk##name>(g.GetDeviceProcAddr(g.device, "vk" #name)))) return false;
    GAME_DEVICE_FUNCTIONS(GAME_LOAD)
#undef GAME_LOAD
    g.GetDeviceQueue(g.device, g.family, 0, &g.queue);
    const VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g.family};
    GAME_TRY(g.CreateCommandPool(g.device, &pool, nullptr, &g.pool));
    VkPhysicalDeviceMemoryProperties memory{};
    g.GetPhysicalDeviceMemoryProperties(g.physical, &memory);
    for (Game::Frame& f : g.frames) {
        const VkCommandBufferAllocateInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        GAME_TRY(g.AllocateCommandBuffers(g.device, &commands, &f.commands));
        const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        GAME_TRY(g.CreateSemaphore(g.device, &semaphore, nullptr, &f.acquired));
        GAME_TRY(g.CreateSemaphore(g.device, &semaphore, nullptr, &f.drawn));
        const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        GAME_TRY(g.CreateFence(g.device, &fence, nullptr, &f.fence));
        VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer.size = Game::kStaging;
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        GAME_TRY(g.CreateBuffer(g.device, &buffer, nullptr, &f.buffer));
        VkMemoryRequirements needed{};
        g.GetBufferMemoryRequirements(g.device, f.buffer, &needed);
        constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = 0;
        while (type < memory.memoryTypeCount && !((needed.memoryTypeBits >> type & 1) && (memory.memoryTypes[type].propertyFlags & kHost) == kHost)) ++type;
        if (type == memory.memoryTypeCount) return false;
        const VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needed.size, type};
        GAME_TRY(g.AllocateMemory(g.device, &allocate, nullptr, &f.memory));
        GAME_TRY(g.BindBufferMemory(g.device, f.buffer, f.memory, 0));
        GAME_TRY(g.MapMemory(g.device, f.memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&f.pixels)));
        const VkCommandBufferAllocateInfo secondary{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, 1};
        GAME_TRY(g.AllocateCommandBuffers(g.device, &secondary, &f.secondary));
        for (size_t i = 0; i < f.inputs.size(); ++i) {
            VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            image.imageType = VK_IMAGE_TYPE_2D;
            image.format = kInputFormats[i];
            image.extent = {kInputWidth, kInputHeight, 1};
            image.mipLevels = image.arrayLayers = 1;
            image.samples = VK_SAMPLE_COUNT_1_BIT;
            image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                | (i ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
            VkImageCreateInfo storage;
            const VkImageCreateInfo* const made = scene_feed::vulkan_observer::EditImage(g.device, &image, storage);
            Check(made != &image && (made->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT), "an attachment may be copied from");
            GAME_TRY(g.CreateImage(g.device, made, nullptr, &f.inputs[i]));
            scene_feed::vulkan_observer::ImageCreated(g.device, *made, f.inputs[i]);
            VkMemoryRequirements size{};
            g.GetImageMemoryRequirements(g.device, f.inputs[i], &size);
            uint32_t local = 0;
            while (!(size.memoryTypeBits >> local & 1)) ++local;
            const VkMemoryAllocateInfo own{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, size.size, local};
            GAME_TRY(g.AllocateMemory(g.device, &own, nullptr, &f.inputMemory[i]));
            GAME_TRY(g.BindImageMemory(g.device, f.inputs[i], f.inputMemory[i], 0));
            VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            view.image = f.inputs[i];
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = kInputFormats[i];
            view.subresourceRange = {VkImageAspectFlags(i ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT), 0, 1, 0, 1};
            GAME_TRY(g.CreateImageView(g.device, &view, nullptr, &f.inputViews[i]));
            scene_feed::vulkan_observer::ViewCreated(view, f.inputViews[i]);
        }
    }
    return true;
}

struct Chain
{
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    std::vector<VkImage> images;
};
// What a game that also reads its images and writes them from compute asks for besides (Enshrouded).
constexpr VkImageUsageFlags kEveryUse = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
bool MakeChain(HWND window, uint32_t width, uint32_t height, VkFormat format, VkSwapchainKHR old, Chain& chain, const char*& why,
    VkImageUsageFlags besides = 0)
{
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.minImageCount = 3;
    info.imageFormat = format;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = {width, height};
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | besides;
    info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    info.clipped = VK_TRUE;
    info.oldSwapchain = old;
    front::Request request;
    request.device = g.device;
    request.info = &info;
    request.window = window;
    chain = Chain{};
    if (!front::Create(request, &chain.handle, why)) return false;
    chain.width = width;
    chain.height = height;
    VkResult result = VK_ERROR_UNKNOWN;
    uint32_t count = 0;
    if (!front::GetImages(chain.handle, &count, nullptr, result) || result != VK_SUCCESS) return false;
    chain.images.resize(count);
    return front::GetImages(chain.handle, &count, chain.images.data(), result) && result == VK_SUCCESS;
}

// What a frame hands its upscaler, by the images of its slot.
struct Handed
{
    bool any = false;
    uint32_t seed = 0;
    uint32_t width = kInputWidth, height = kInputHeight;   // the part rendered
    bool half = false;              // the vectors in half floats
    bool portrait = false;          // a smaller view's call before the scene's and one after it
    bool secondary = false;         // recorded on a secondary command buffer
    bool bare = false;              // the images alone, without views (FSR)
    bool observed = false;          // handed to nothing: drawn, for the observer to find. In the first frame's images
};
struct Drawn
{
    VkResult result = VK_ERROR_UNKNOWN;
    Game::Frame* frame = nullptr;
    uint32_t index = 0;
};

void Barrier(VkCommandBuffer commands, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkAccessFlags before,
    VkAccessFlags after, VkPipelineStageFlags source, VkPipelineStageFlags target)
{
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = before;
    barrier.dstAccessMask = after;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0, 1, 0, 1};
    g.CmdPipelineBarrier(commands, source, target, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// The passes a game would draw its scene in, as the menu's wrappers report them: 40 draws in two passes over a cleared
// depth, then a few over it cleared again.
void DrawObserved(VkCommandBuffer commands, const Game::Frame& images)
{
    namespace observer = scene_feed::vulkan_observer;
    if (!observer::Counting()) return;
    observer::Begun(commands);
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, vectors{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = images.inputViews[0];
    vectors.imageView = images.inputViews[2];
    depth.imageLayout = vectors.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;   // as HandOver leaves them
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    vectors.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO}, edited;
    VkRenderingAttachmentInfo kept;
    pass.colorAttachmentCount = 1;
    pass.pColorAttachments = &vectors;
    pass.pDepthAttachment = &depth;
    const VkRenderingInfo* const used = observer::EditRendering(&pass, edited, kept);
    Check(used == &edited && used->pDepthAttachment->storeOp == VK_ATTACHMENT_STORE_OP_STORE, "a depth the game would drop is kept");
    observer::RenderingBegins(commands, pass);
    observer::Drawn(commands, 30);
    observer::Ended(commands);
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    observer::RenderingBegins(commands, pass);
    observer::Drawn(commands, 10);
    observer::Ended(commands);
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    pass.colorAttachmentCount = 0;
    observer::RenderingBegins(commands, pass);
    observer::Drawn(commands, 5);
    observer::Ended(commands);
}

// The inputs written into the slot's images, then the call: where the game's upscaler would be evaluated.
bool HandOver(Game::Frame& f, const Handed& handed, VkDeviceSize offset)
{
    Game::Frame& images = handed.observed ? g.frames[0] : f;
    float* const depth = reinterpret_cast<float*>(f.pixels + offset);
    float* const wide = depth + kInputWidth * kInputHeight;
    uint16_t* const half = reinterpret_cast<uint16_t*>(wide + kInputWidth * kInputHeight * 2);
    for (uint32_t y = 0; y < kInputHeight; ++y)
        for (uint32_t x = 0; x < kInputWidth; ++x) {
            const size_t at = size_t(y) * kInputWidth + x;
            depth[at] = DepthAt(x, y, handed.seed);
            for (uint32_t c = 0; c < 2; ++c) {
                wide[at * 2 + c] = MotionAt(x, y, handed.seed, c != 0);
                half[at * 2 + c] = Half(MotionAt(x, y, handed.seed, c != 0));
            }
        }
    const VkDeviceSize offsets[3] = {offset, offset + VkDeviceSize(reinterpret_cast<uint8_t*>(wide) - reinterpret_cast<uint8_t*>(depth)),
        offset + VkDeviceSize(reinterpret_cast<uint8_t*>(half) - reinterpret_cast<uint8_t*>(depth))};
    for (size_t i = 0; i < images.inputs.size(); ++i) {
        const VkImageAspectFlags aspect = i ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
        Barrier(f.commands, images.inputs[i], aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy copy{};
        copy.bufferOffset = offsets[i];
        copy.imageSubresource = {aspect, 0, 0, 1};
        copy.imageExtent = {kInputWidth, kInputHeight, 1};
        g.CmdCopyBufferToImage(f.commands, f.buffer, images.inputs[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        Barrier(f.commands, images.inputs[i], aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    if (handed.observed) { DrawObserved(f.commands, images); return true; }
    xess_vulkan::DlssInputs in;
    const size_t motion = handed.half ? 2 : 1;
    in.depth = f.inputs[0];
    in.depthView = f.inputViews[0];
    in.depthFormat = kInputFormats[0];
    in.motion = f.inputs[motion];
    in.motionView = f.inputViews[motion];
    in.motionFormat = kInputFormats[motion];
    if (handed.bare) in.depthView = in.motionView = VK_NULL_HANDLE;
    in.renderWidth = in.motionWidth = handed.width;
    in.renderHeight = in.motionHeight = handed.height;
    in.outputWidth = 640;
    in.outputHeight = 360;
    in.jitterX = 0.25f;
    in.jitterY = -0.125f;
    in.motionScaleX = 2.0f;
    in.motionScaleY = -3.0f;
    in.flagsKnown = in.depthInverted = true;
    in.reset = handed.seed == 5;
    const uint32_t runtime = uint32_t(game_inputs::Runtime::eDlss);
    VkCommandBuffer target = f.commands;
    if (handed.secondary) {
        VkCommandBufferInheritanceInfo inherited{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &inherited};
        g.BeginCommandBuffer(f.secondary, &begin);
        target = f.secondary;
    }
    xess_vulkan::DlssInputs portrait = in;
    portrait.renderWidth = portrait.motionWidth = 64;
    portrait.renderHeight = portrait.motionHeight = 64;
    bool recorded = !handed.portrait || front::RecordInputs(target, portrait, runtime);
    recorded = front::RecordInputs(target, in, runtime) && recorded;
    if (handed.portrait) recorded = front::RecordInputs(target, portrait, runtime) && recorded;
    if (handed.secondary) {
        g.EndCommandBuffer(f.secondary);
        if (front::WatchesSubmits()) front::Executing(f.commands, &f.secondary, 1);
        g.CmdExecuteCommands(f.commands, 1, &f.secondary);
    }
    return recorded;
}

// One frame of four quarters whose colours turn with `seed`, submitted. `expected`: the bytes given to the image.
Drawn Draw(const Chain& chain, uint32_t seed, std::vector<uint8_t>& expected, const Handed& handed = {})
{
    static constexpr uint8_t kColours[4][4] = {{250, 10, 20, 255}, {30, 240, 40, 255}, {50, 60, 230, 255}, {200, 210, 90, 255}};
    Drawn drawn;
    Game::Frame& f = g.frames[g.frame++ % Game::kFrames];
    drawn.frame = &f;
    g.WaitForFences(g.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    if (!front::Acquire(chain.handle, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &drawn.index, drawn.result) || drawn.result != VK_SUCCESS) return drawn;
    g.ResetFences(g.device, 1, &f.fence);
    expected.resize(size_t(chain.width) * chain.height * 4);
    for (uint32_t y = 0; y < chain.height; ++y)
        for (uint32_t x = 0; x < chain.width; ++x) {
            const uint32_t quarter = (x >= chain.width / 2 ? 1u : 0u) + (y >= chain.height / 2 ? 2u : 0u);
            uint8_t* const texel = expected.data() + (size_t(y) * chain.width + x) * 4;
            std::memcpy(texel, kColours[(quarter + seed) % 4], 4);
            texel[0] = uint8_t(texel[0] ^ (x & 7));   // no two neighbours alike: a wrong tiling cannot pass
        }
    std::memcpy(f.pixels, expected.data(), expected.size());
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    g.BeginCommandBuffer(f.commands, &begin);
    if (handed.any) Check(HandOver(f, handed, expected.size()), "the game's inputs are recorded");
    const VkImage image = chain.images[drawn.index];
    Barrier(f.commands, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {chain.width, chain.height, 1};
    g.CmdCopyBufferToImage(f.commands, f.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    Barrier(f.commands, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    g.EndCommandBuffer(f.commands);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = submit.commandBufferCount = submit.signalSemaphoreCount = 1;
    submit.pWaitSemaphores = &f.acquired;
    submit.pWaitDstStageMask = &stage;
    submit.pCommandBuffers = &f.commands;
    submit.pSignalSemaphores = &f.drawn;
    if (front::WatchesSubmits()) front::Submitting(g.queue, &f.commands, 1, &f.drawn, 1);   // as the menu's vkQueueSubmit wrapper does
    drawn.result = g.QueueSubmit(g.queue, 1, &submit, f.fence);
    return drawn;
}
VkResult Show(const Chain& chain, const Drawn& drawn)
{
    if (drawn.result != VK_SUCCESS) return drawn.result;
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = present.swapchainCount = 1;
    present.pWaitSemaphores = &drawn.frame->drawn;
    present.pSwapchains = &chain.handle;
    present.pImageIndices = &drawn.index;
    VkResult result = VK_ERROR_UNKNOWN;
    if (!front::Present(g.queue, &present, result)) return VK_ERROR_UNKNOWN;
    return result;
}
VkResult DrawAndPresent(const Chain& chain, uint32_t seed, std::vector<uint8_t>& expected, uint32_t& index)
{
    const Drawn drawn = Draw(chain, seed, expected);
    index = drawn.index;
    return Show(chain, drawn);
}

// Whether the last present was handed exactly these inputs.
bool Got(const Handed& handed)
{
    const auto& c = gCaptured;
    if (!handed.any) return !c.gameInput && !c.depth && !c.velocity;
    if (handed.observed ? (c.gameInput || !c.depthKey || !c.velocityKey || c.depthDraws != 40 || c.jitterDeclared) : (!c.jitterDeclared
            || c.gameInput != uint32_t(game_inputs::Runtime::eDlss) || c.gameJitterX != 0.25f || c.gameJitterY != -0.125f || c.gameScaleX != 2.0f
            || c.gameScaleY != -3.0f || c.gameReset != (handed.seed == 5))) {
        std::printf("capture: input=%u depth key=%llu draws=%u, not as %s\n", c.gameInput, static_cast<unsigned long long>(c.depthKey), c.depthDraws,
            handed.observed ? "observed" : "handed over");
        return false;
    }
    if (!c.depthFresh || !c.velocityFresh || c.depthRead != DXGI_FORMAT_R32_FLOAT
        || c.depthWidth != handed.width || c.depthHeight != handed.height || c.velocityWidth != handed.width || c.velocityHeight != handed.height
        || c.velocityFormat != (handed.half ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R32G32_FLOAT) || gMotionFormat != c.velocityFormat
        || !c.reversedKnown || !c.reversed || gDepthWidth < handed.width || gDepthHeight < handed.height
        || gMotionWidth < handed.width || gMotionHeight < handed.height || gDepth.empty() || gMotion.empty()) {
        std::printf("capture: input=%u depth %ux%u vectors %ux%u format=%u seed wanted=%u\n", c.gameInput, c.depthWidth, c.depthHeight, c.velocityWidth,
            c.velocityHeight, unsigned(c.velocityFormat), handed.seed);
        return false;
    }
    for (uint32_t y = 0; y < handed.height; ++y)
        for (uint32_t x = 0; x < handed.width; ++x) {
            float depth = 0.0f;
            std::memcpy(&depth, gDepth.data() + (size_t(y) * gDepthWidth + x) * 4, 4);
            bool same = depth == DepthAt(x, y, handed.seed);
            for (uint32_t channel = 0; channel < 2 && same; ++channel) {
                const float wanted = MotionAt(x, y, handed.seed, channel != 0);
                const uint8_t* const texel = gMotion.data() + (size_t(y) * gMotionWidth + x) * (handed.half ? 4 : 8);
                if (handed.half) {
                    const uint16_t bits = Half(wanted);
                    same = !std::memcmp(texel + channel * 2, &bits, 2);
                } else same = !std::memcmp(texel + channel * 4, &wanted, 4);
            }
            if (same) continue;
            std::printf("capture differs at %u,%u: depth %f, expected %f (seed %u)\n", x, y, double(depth), double(DepthAt(x, y, handed.seed)), handed.seed);
            return false;
        }
    return true;
}
// A game with no upscaler: the observer finds its depth and vectors.
void Observed(const Chain& chain)
{
    std::vector<uint8_t> expected;
    Handed handed{true, 200, kInputWidth, kInputHeight, true};
    handed.observed = true;
    // The first frame shows which images the scene is drawn into.
    Check(Show(chain, Draw(chain, 0, expected, handed)) == VK_SUCCESS && gShown == expected && Got({}), "a first frame is only looked at");
    uint32_t exact = 0;
    for (uint32_t i = 1; i <= 20; ++i) {
        g.QueueWaitIdle(g.queue);       // one set of images for every frame
        handed.seed = 200 + i;
        exact += Show(chain, Draw(chain, i, expected, handed)) == VK_SUCCESS && gShown == expected && Got(handed);
    }
    std::printf("%u of 20 frames came with the depth and vectors the observer found\n", exact);
    Check(exact == 20, "the scene's depth and vectors are found, after its last pass and before what is drawn over it");
    Check(Show(chain, Draw(chain, 0, expected)) == VK_SUCCESS && gShown == expected && Got({}), "a frame that draws no scene has none");
    char text[600]{};
    front::Describe(text, sizeof(text));
    std::printf("%s\n", text);
}
void Inputs(const Chain& chain)
{
    std::vector<uint8_t> expected, later;
    Check(front::TakesInputs(), "the front takes the game's upscaler inputs");
    uint32_t exact = 0;
    for (uint32_t i = 0; i < 12; ++i) {
        const Handed handed{true, i, kInputWidth, kInputHeight, (i & 1) != 0};
        exact += Show(chain, Draw(chain, i, expected, handed)) == VK_SUCCESS && gShown == expected && Got(handed);
    }
    std::printf("%u of 12 frames came with their depth and vectors\n", exact);
    Check(exact == 12, "depth and vectors arrive value for value, in both vector formats");
    // The game works on its next frame before it presents this one.
    uint32_t paired = 0;
    for (uint32_t i = 0; i < 6; ++i) {
        const Handed now{true, 20 + i * 2}, next{true, 21 + i * 2};
        const Drawn first = Draw(chain, i, expected, now), second = Draw(chain, i + 1, later, next);
        paired += Show(chain, first) == VK_SUCCESS && gShown == expected && Got(now);
        paired += Show(chain, second) == VK_SUCCESS && gShown == later && Got(next);
    }
    Check(paired == 12, "with two frames under way each present gets its own frame's inputs");
    Handed handed{true, 40};
    handed.portrait = true;
    Check(Show(chain, Draw(chain, 0, expected, handed)) == VK_SUCCESS && Got(handed), "of several calls in a frame the largest view is taken");
    handed = Handed{true, 41, 288, 160};
    Check(Show(chain, Draw(chain, 1, expected, handed)) == VK_SUCCESS && Got(handed), "a part of a larger image is taken as that part");
    handed = Handed{true, 42};
    handed.secondary = true;
    Check(Show(chain, Draw(chain, 2, expected, handed)) == VK_SUCCESS && Got(handed), "a call on a secondary command buffer is found");
    // Enough of them that the first views are let go while the ring runs on.
    exact = 0;
    for (uint32_t i = 0; i < 80; ++i) {
        handed = Handed{true, 60 + i, kInputWidth, kInputHeight, (i & 1) != 0};
        handed.bare = true;
        exact += Show(chain, Draw(chain, i, expected, handed)) == VK_SUCCESS && Got(handed);
    }
    Check(exact == 80, "images handed over without views arrive too");
    Check(Show(chain, Draw(chain, 3, expected)) == VK_SUCCESS && gShown == expected && Got({}), "a frame without a call has none, not the last one's");
    handed = Handed{true, 43};
    Check(Show(chain, Draw(chain, 0, expected, handed)) == VK_SUCCESS && Got(handed), "and the next frame's arrive again");
    char text[400]{};
    front::Describe(text, sizeof(text));
    std::printf("%s\n", text);
}
bool Frames(const Chain& chain, DXGI_FORMAT format, uint32_t count, const char* what)
{
    std::vector<uint8_t> expected;
    std::set<uint32_t> used;
    uint32_t exact = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = 0;
        const int before = gPresents;
        const VkResult result = DrawAndPresent(chain, i, expected, index);
        used.insert(index);
        if (result == VK_SUCCESS && gPresents == before + 1 && gShownWidth == chain.width && gShownHeight == chain.height
            && gShownFormat == format && gShown == expected) ++exact;
        else std::printf("frame %u: result=%d shown %ux%u format=%u bytes=%s\n", i, int(result), gShownWidth, gShownHeight, unsigned(gShownFormat),
            gShown == expected ? "equal" : "different");
    }
    std::printf("%s: %u of %u frames exact, %zu images used\n", what, exact, count, used.size());
    return Check(exact == count && used.size() == chain.images.size(), what);
}
bool Size(HWND window, uint32_t width, uint32_t height)
{
    return SetWindowPos(window, nullptr, 0, 0, int(width), int(height), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}
}

int main()
{
    if (!MakeInstance()) { std::printf("SKIPPED: no Vulkan instance\n"); return 77; }
    if (!MakeDevice()) { std::printf("SKIPPED: no Vulkan device that shares with DirectX 12\n"); return gFailures ? 1 : 77; }
    Check(front::DeviceReady(), "a device is ready for the front");
    const HINSTANCE module = GetModuleHandleW(nullptr);
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = &DefWindowProcW;
    windowClass.hInstance = module;
    windowClass.lpszClassName = L"SceneFeedVulkanFrontTest";
    RegisterClassW(&windowClass);
    // Without a frame, so the client area is the size asked for. Never shown.
    const HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"front test", WS_POPUP, 64, 64, 640, 360, nullptr, nullptr, module, nullptr);
    if (!Check(window != nullptr, "a window")) return 1;

    Chain first, second, third;
    const char* why = "";
    Check(!MakeChain(window, 640, 360, VK_FORMAT_R8G8B8A8_UNORM, VK_NULL_HANDLE, first, why) && !std::strcmp(why, "entries_not_wrapped"),
        "no chain is taken before every entry point is the menu's");
    for (const char* entry : {"vkCreateSwapchainKHR", "vkQueuePresentKHR", "vkDestroySwapchainKHR", "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR"})
        front::EntryWrapped(entry);
    if (!Check(MakeChain(window, 640, 360, VK_FORMAT_R8G8B8A8_UNORM, VK_NULL_HANDLE, first, why, kEveryUse), "a chain is made, for every use")) {
        std::printf("step: %s\n", why);
        return 1;
    }
    Check(front::Active() && bridge::Active() && first.images.size() == 3 && gChainsMade == 1, "the bridge is active with the images asked for");
    {
        uint32_t two = 2;
        VkImage images[2]{};
        VkResult result = VK_SUCCESS;
        Check(front::GetImages(first.handle, &two, images, result) && result == VK_INCOMPLETE && two == 2, "too few image slots answer VK_INCOMPLETE");
    }
    Frames(first, DXGI_FORMAT_R8G8B8A8_UNORM, 24, "frames reach the DirectX 12 chain byte for byte");
    {
        // Every image held: nothing to hand out until one is presented.
        std::vector<uint32_t> taken;
        VkResult result = VK_SUCCESS;
        const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence = VK_NULL_HANDLE;
        g.CreateFence(g.device, &info, nullptr, &fence);
        for (size_t i = 0; i < first.images.size(); ++i) {
            uint32_t index = 0;
            if (front::Acquire(first.handle, UINT64_MAX, VK_NULL_HANDLE, fence, &index, result) && result == VK_SUCCESS) {
                Check(g.WaitForFences(g.device, 1, &fence, VK_TRUE, 5'000'000'000ull) == VK_SUCCESS, "an acquire's fence is signalled");
                g.ResetFences(g.device, 1, &fence);
                taken.push_back(index);
            }
        }
        uint32_t index = 0;
        front::Acquire(first.handle, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, &index, result);
        Check(taken.size() == first.images.size() && result == VK_NOT_READY, "with every image held an acquire is not ready");
        for (const uint32_t held : taken) {
            VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            present.swapchainCount = 1;
            present.pSwapchains = &first.handle;
            present.pImageIndices = &held;
            front::Present(g.queue, &present, result);
        }
        Check(result == VK_SUCCESS, "images presented without semaphores");
        g.DestroyFence(g.device, fence, nullptr);
    }

    // The window grows. The game is sent for a new chain, destroys the old one first (DXVK) and comes back.
    Size(window, 800, 450);
    std::vector<uint8_t> expected;
    uint32_t index = 0;
    Check(DrawAndPresent(first, 0, expected, index) == VK_ERROR_OUT_OF_DATE_KHR && gShown == expected,
        "a frame on a window of another size is shown and answers out of date");
    {
        VkResult result = VK_SUCCESS;
        front::Acquire(first.handle, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, &index, result);
        Check(result == VK_ERROR_OUT_OF_DATE_KHR, "and so does the next acquire");
    }
    Check(front::Destroy(g.device, first.handle) && front::Active(), "the presentation chain outlives the game's handle");
    if (!Check(MakeChain(window, 800, 450, VK_FORMAT_B8G8R8A8_SRGB, VK_NULL_HANDLE, second, why), "a chain of another size and format")) {
        std::printf("step: %s\n", why);
        return 1;
    }
    Check(gChainsMade == 1, "it is the same presentation chain, resized");
    Frames(second, DXGI_FORMAT_B8G8R8A8_UNORM, 12, "an sRGB image's bytes are carried as they are");
    front::QueueSeen(g.device, g.family, g.queue);
    Observed(second);
    Inputs(second);   // on a presentation chain that was resized

    // Replaced through oldSwapchain, at the same size.
    if (!Check(MakeChain(window, 800, 450, VK_FORMAT_A2B10G10R10_UNORM_PACK32, second.handle, third, why), "a chain that replaces one")) {
        std::printf("step: %s\n", why);
        return 1;
    }
    {
        VkResult result = VK_SUCCESS;
        front::Acquire(second.handle, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, &index, result);
        Check(result == VK_ERROR_OUT_OF_DATE_KHR, "the replaced chain is out of date");
    }
    Check(front::Destroy(g.device, second.handle), "the replaced chain is destroyed");
    Frames(third, DXGI_FORMAT_R10G10B10A2_UNORM, 12, "ten-bit images are carried as they are");

    // A chain the front does not take: the window is given back, and the bridge can be claimed again.
    Chain refused;
    Check(!MakeChain(window, 800, 450, VK_FORMAT_R5G6B5_UNORM_PACK16, third.handle, refused, why) && !std::strcmp(why, "format"), "a format it does not carry is refused");
    Check(front::GiveBack(window, third.handle) && !front::Active() && !bridge::Active(), "the window is given back");
    Check(front::Destroy(g.device, third.handle), "its last chain is destroyed afterwards");
    Check(MakeChain(window, 800, 450, VK_FORMAT_B8G8R8A8_UNORM, VK_NULL_HANDLE, first, why) && gChainsMade == 2, "and a new one can be made");
    Frames(first, DXGI_FORMAT_B8G8R8A8_UNORM, 6, "which carries frames again");

    {
        const auto held = front::HoldQueue(g.device);
        Check(g.DeviceWaitIdle(g.device) == VK_SUCCESS, "the device goes idle with chains alive");
    }
    front::Destroy(g.device, first.handle);
    front::SurfaceDestroyed(window);
    Check(!front::Active() && !bridge::Active(), "the presentation chain goes with the surface");
    Check(!front::TakesInputs(), "and with it the inputs");
    front::DeviceDestroying(g.device);
    Check(!front::DeviceReady(), "and none once it is destroyed");
    for (Game::Frame& f : g.frames) {
        for (size_t i = 0; i < f.inputs.size(); ++i) {
            g.DestroyImageView(g.device, f.inputViews[i], nullptr);
            g.DestroyImage(g.device, f.inputs[i], nullptr);
            g.FreeMemory(g.device, f.inputMemory[i], nullptr);
        }
        g.DestroyBuffer(g.device, f.buffer, nullptr);
        g.FreeMemory(g.device, f.memory, nullptr);
        g.DestroyFence(g.device, f.fence, nullptr);
        g.DestroySemaphore(g.device, f.acquired, nullptr);
        g.DestroySemaphore(g.device, f.drawn, nullptr);
    }
    g.DestroyCommandPool(g.device, g.pool, nullptr);
    g.DestroyDevice(g.device, nullptr);
    g.DestroyInstance(g.instance, nullptr);
    DestroyWindow(window);
    std::printf("%s: %d failure(s)\n", gFailures ? "FAILED" : "PASSED", gFailures);
    return gFailures ? 1 : 0;
}
