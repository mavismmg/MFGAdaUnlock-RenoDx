// SPDX-License-Identifier: MIT
// 2.0.0: a Vulkan game without any upscaler or frame generation, for scene_feed/feed_vulkan.cpp: scene_app.cpp's
// field of cubes, drawn with dynamic rendering into a float target with its depth (and motion vectors, with
// --velocity), tone mapped into the swap chain's image, with a bar of interface over it.
//
//   scene_vk_app.exe [seconds=10] [--velocity] [--resize] [--abrupt]
//
// Prints "scene_vk_app: frames N, last present R" and exits 0 when every present worked; 77 without an NVIDIA card.
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <mmsystem.h>
#include <vulkan/vulkan.h>

#include <DirectXMath.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "assume_focus.hpp"
#include "crash_note.hpp"
#include "scene_vk_app_spv.h"

using namespace DirectX;

namespace {
[[noreturn]] void Fail(const char* what, long code = 0, int exit_code = 1) {
  std::printf("scene_vk_app: FAIL %s (%ld)\n", what, code);
  std::fflush(stdout);
  ExitProcess(exit_code);
}
void Check(VkResult r, const char* what) {
  if (r < 0) Fail(what, r);
}
PFN_vkGetInstanceProcAddr gipa = nullptr;
PFN_vkGetDeviceProcAddr gdpa = nullptr;
VkInstance instance = VK_NULL_HANDLE;
VkDevice device = VK_NULL_HANDLE;
VkPhysicalDevice physical = VK_NULL_HANDLE;
template <class F> F Inst(const char* name) {
  const auto f = reinterpret_cast<F>(gipa(instance, name));
  if (!f) Fail(name);
  return f;
}
template <class F> F Dev(const char* name) {
  const auto f = reinterpret_cast<F>(gdpa(device, name));
  if (!f) Fail(name);
  return f;
}
#define VK_I(name) static const auto name = Inst<PFN_##name>(#name)
#define VK_D(name) static const auto name = Dev<PFN_##name>(#name)

struct Frame {
  XMFLOAT4X4 vp, prev;
  float size[4];
};
constexpr uint32_t kDraws = 320, kPerDraw = 3, kFrames = 2;
XMMATRIX View(double t, uint32_t w, uint32_t h) {
  const float x = float(std::sin(t * 1.5) * 6), yaw = float(std::sin(t * 1.3) * 0.8);
  const XMVECTOR eye = XMVectorSet(x, 1.5f, -6, 1), dir = XMVectorSet(std::sin(yaw), -0.08f, std::cos(yaw), 0);
  return XMMatrixLookToLH(eye, dir, XMVectorSet(0, 1, 0, 0)) * XMMatrixPerspectiveFovLH(1.05f, float(w) / float(h), 0.1f, 500);
}
constexpr VkFormat kColor = VK_FORMAT_R16G16B16A16_SFLOAT, kMotion = VK_FORMAT_R16G16_SFLOAT, kDepth = VK_FORMAT_D32_SFLOAT,
                   kBack = VK_FORMAT_B8G8R8A8_UNORM;
constexpr VkImageLayout kUndefined = VK_IMAGE_LAYOUT_UNDEFINED, kAttachment = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kPresent = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                        kDepthLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
struct Image {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
};

struct App {
  bool velocity = false;
  HWND window = nullptr;
  uint32_t width = 1280, height = 720, family = 0;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  VkSwapchainKHR chain = VK_NULL_HANDLE;
  std::vector<VkImage> backs;
  std::vector<VkImageView> back_views;
  std::vector<VkSemaphore> rendered;
  Image color, motion, depth;
  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline scene = VK_NULL_HANDLE, post = VK_NULL_HANDLE;
  VkDescriptorSet sets[kFrames]{};
  VkBuffer constants = VK_NULL_HANDLE;
  char* mapped = nullptr;
  VkCommandBuffer commands[kFrames]{};
  VkSemaphore acquired[kFrames]{};
  VkFence fences[kFrames]{};
  uint32_t turn = 0;

  uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags wanted) {
    VK_I(vkGetPhysicalDeviceMemoryProperties);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    Fail("memory type");
  }
  static VkImageAspectFlags Aspect(VkFormat format) {
    return format == kDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
  }
  VkImageView MakeView(VkImage image, VkFormat format) {
    VK_D(vkCreateImageView);
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.subresourceRange = {Aspect(format), 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    Check(vkCreateImageView(device, &info, nullptr, &view), "view");
    return view;
  }
  Image MakeImage(VkFormat format) {
    VK_D(vkCreateImage); VK_D(vkGetImageMemoryRequirements); VK_D(vkAllocateMemory); VK_D(vkBindImageMemory);
    Image r;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                 (format == kDepth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    Check(vkCreateImage(device, &info, nullptr, &r.image), "image");
    VkMemoryRequirements need{};
    vkGetImageMemoryRequirements(device, r.image, &need);
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    a.allocationSize = need.size;
    a.memoryTypeIndex = MemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Check(vkAllocateMemory(device, &a, nullptr, &r.memory), "image memory");
    Check(vkBindImageMemory(device, r.image, r.memory, 0), "bind image");
    r.view = MakeView(r.image, format);
    return r;
  }
  void Drop(Image& i) {
    VK_D(vkDestroyImageView); VK_D(vkDestroyImage); VK_D(vkFreeMemory);
    vkDestroyImageView(device, i.view, nullptr);
    vkDestroyImage(device, i.image, nullptr);
    vkFreeMemory(device, i.memory, nullptr);
    i = {};
  }
  // As a game does after a new window size: the old chain is handed over, then destroyed.
  void Targets() {
    VK_I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    VK_D(vkCreateSwapchainKHR); VK_D(vkDestroySwapchainKHR); VK_D(vkGetSwapchainImagesKHR);
    VK_D(vkCreateSemaphore); VK_D(vkUpdateDescriptorSets);
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
    if (caps.currentExtent.width != 0xffffffffu) width = caps.currentExtent.width, height = caps.currentExtent.height;
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface;
    info.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    info.imageFormat = kBack;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = {width, height};
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    info.oldSwapchain = chain;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    Check(vkCreateSwapchainKHR(device, &info, nullptr, &made), "swap chain");
    if (chain) vkDestroySwapchainKHR(device, chain, nullptr);
    chain = made;
    uint32_t count = 0;
    vkGetSwapchainImagesKHR(device, chain, &count, nullptr);
    backs.resize(count);
    Check(vkGetSwapchainImagesKHR(device, chain, &count, backs.data()), "swap chain images");
    back_views.clear();
    for (VkImage i : backs) back_views.push_back(MakeView(i, kBack));
    while (rendered.size() < count) {
      const VkSemaphoreCreateInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      rendered.emplace_back();
      Check(vkCreateSemaphore(device, &s, nullptr, &rendered.back()), "semaphore");
    }
    color = MakeImage(kColor);
    motion = MakeImage(kMotion);
    depth = MakeImage(kDepth);
    for (uint32_t i = 0; i < kFrames; ++i) {
      const VkDescriptorBufferInfo buffer{constants, 256 * i, sizeof(Frame)};
      const VkDescriptorImageInfo image{VK_NULL_HANDLE, color.view, kRead};
      VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
      for (auto& x : w) x.dstSet = sets[i], x.descriptorCount = 1;
      w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      w[0].pBufferInfo = &buffer;
      w[1].dstBinding = 1;
      w[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      w[1].pImageInfo = &image;
      vkUpdateDescriptorSets(device, 2, w, 0, nullptr);
    }
  }
  template <size_t A, size_t B>
  VkPipeline Pipeline(const uint32_t (&vs)[A], const uint32_t (&ps)[B], const char* vs_name, const char* ps_name, bool is_scene) {
    VK_D(vkCreateShaderModule); VK_D(vkCreateGraphicsPipelines);
    VkPipelineShaderStageCreateInfo stages[2]{};
    const auto stage = [&](int i, const uint32_t* code, size_t bytes, const char* name, VkShaderStageFlagBits bit) {
      VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      info.codeSize = bytes;
      info.pCode = code;
      stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].stage = bit;
      stages[i].pName = name;
      Check(vkCreateShaderModule(device, &info, nullptr, &stages[i].module), name);
    };
    stage(0, vs, sizeof(vs), vs_name, VK_SHADER_STAGE_VERTEX_BIT);
    stage(1, ps, sizeof(ps), ps_name, VK_SHADER_STAGE_FRAGMENT_BIT);
    const VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = ds.depthWriteEnable = is_scene;
    ds.depthCompareOp = VK_COMPARE_OP_LESS;
    VkPipelineColorBlendAttachmentState write[2]{};
    write[0].colorWriteMask = write[1].colorWriteMask = 0xf;
    const uint32_t targets = is_scene && velocity ? 2 : 1;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = targets;
    blend.pAttachments = write;
    const VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = states;
    const VkFormat formats[]{is_scene ? kColor : kBack, kMotion};
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = targets;
    rendering.pColorAttachmentFormats = formats;
    rendering.depthAttachmentFormat = is_scene ? kDepth : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &ds;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    VkPipeline made = VK_NULL_HANDLE;
    Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &made), "pipeline");
    return made;
  }
  void Start() {
    const HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
    if (!loader) Fail("vulkan-1.dll", long(GetLastError()), 77);
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "scene_vk_app";
    app.apiVersion = VK_API_VERSION_1_3;
    const char* names[]{"VK_KHR_surface", "VK_KHR_win32_surface"};
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    ii.enabledExtensionCount = 2;
    ii.ppEnabledExtensionNames = names;
    if (create(&ii, nullptr, &instance) != VK_SUCCESS) Fail("vkCreateInstance", 0, 77);
    gdpa = Inst<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    VK_I(vkEnumeratePhysicalDevices); VK_I(vkGetPhysicalDeviceProperties); VK_I(vkGetPhysicalDeviceQueueFamilyProperties);
    VK_I(vkCreateWin32SurfaceKHR); VK_I(vkCreateDevice);
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> all(count);
    vkEnumeratePhysicalDevices(instance, &count, all.data());
    for (VkPhysicalDevice p : all) {
      VkPhysicalDeviceProperties props{};
      vkGetPhysicalDeviceProperties(p, &props);
      if (props.vendorID == 0x10de && !physical) physical = p;
    }
    if (!physical) Fail("no NVIDIA Vulkan device", 0, 77);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    VkWin32SurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    si.hinstance = GetModuleHandleW(nullptr);
    si.hwnd = window;
    Check(vkCreateWin32SurfaceKHR(instance, &si, nullptr, &surface), "surface");
    const float priority = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = f13.synchronization2 = VK_TRUE;
    const char* swapchain = "VK_KHR_swapchain";
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.pNext = &f13;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = 1;
    di.ppEnabledExtensionNames = &swapchain;
    Check(vkCreateDevice(physical, &di, nullptr, &device), "device");
    VK_D(vkGetDeviceQueue); VK_D(vkCreateBuffer); VK_D(vkGetBufferMemoryRequirements); VK_D(vkAllocateMemory);
    VK_D(vkBindBufferMemory); VK_D(vkMapMemory); VK_D(vkCreateDescriptorSetLayout); VK_D(vkCreatePipelineLayout);
    VK_D(vkCreateDescriptorPool); VK_D(vkAllocateDescriptorSets); VK_D(vkCreateCommandPool);
    VK_D(vkAllocateCommandBuffers); VK_D(vkCreateSemaphore); VK_D(vkCreateFence);
    vkGetDeviceQueue(device, family, 0, &queue);
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = 256 * kFrames;
    bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    Check(vkCreateBuffer(device, &bi, nullptr, &constants), "buffer");
    VkMemoryRequirements need{};
    vkGetBufferMemoryRequirements(device, constants, &need);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = need.size;
    ai.memoryTypeIndex = MemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory memory = VK_NULL_HANDLE;
    Check(vkAllocateMemory(device, &ai, nullptr, &memory), "buffer memory");
    Check(vkBindBufferMemory(device, constants, memory, 0), "bind buffer");
    Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&mapped)), "map");
    const VkDescriptorSetLayoutBinding bindings[]{{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr},
                                                  {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 2;
    li.pBindings = bindings;
    Check(vkCreateDescriptorSetLayout(device, &li, nullptr, &set_layout), "set layout");
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &set_layout;
    Check(vkCreatePipelineLayout(device, &pi, nullptr, &layout), "pipeline layout");
    const VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kFrames}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kFrames}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = kFrames;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    VkDescriptorPool sets_pool = VK_NULL_HANDLE;
    Check(vkCreateDescriptorPool(device, &dpi, nullptr, &sets_pool), "descriptor pool");
    const VkDescriptorSetLayout layouts[]{set_layout, set_layout};
    VkDescriptorSetAllocateInfo dsi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsi.descriptorPool = sets_pool;
    dsi.descriptorSetCount = kFrames;
    dsi.pSetLayouts = layouts;
    Check(vkAllocateDescriptorSets(device, &dsi, sets), "descriptor sets");
    scene = Pipeline(kSceneVs, kScenePs, "SceneVs", "ScenePs", true);
    post = Pipeline(kFullVs, kPostPs, "FullVs", "PostPs", false);
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = family;
    VkCommandPool pool = VK_NULL_HANDLE;
    Check(vkCreateCommandPool(device, &cpi, nullptr, &pool), "command pool");
    VkCommandBufferAllocateInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbi.commandPool = pool;
    cbi.commandBufferCount = kFrames;
    Check(vkAllocateCommandBuffers(device, &cbi, commands), "command buffers");
    for (uint32_t i = 0; i < kFrames; ++i) {
      const VkSemaphoreCreateInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      const VkFenceCreateInfo f{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
      Check(vkCreateSemaphore(device, &s, nullptr, &acquired[i]), "semaphore");
      Check(vkCreateFence(device, &f, nullptr, &fences[i]), "fence");
    }
    Targets();
  }
  void Move(VkCommandBuffer list, VkImage image, VkFormat format, VkImageLayout from, VkImageLayout to) {
    VK_D(vkCmdPipelineBarrier);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {Aspect(format), 0, 1, 0, 1};
    vkCmdPipelineBarrier(list, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  }
  VkResult Draw(const Frame& frame) {
    VK_D(vkWaitForFences); VK_D(vkResetFences); VK_D(vkAcquireNextImageKHR); VK_D(vkBeginCommandBuffer); VK_D(vkEndCommandBuffer);
    VK_D(vkCmdBeginRendering); VK_D(vkCmdEndRendering); VK_D(vkCmdBindPipeline); VK_D(vkCmdBindDescriptorSets);
    VK_D(vkCmdSetViewport); VK_D(vkCmdSetScissor); VK_D(vkCmdDraw); VK_D(vkQueueSubmit); VK_D(vkQueuePresentKHR);
    const uint32_t i = turn++ % kFrames;
    Check(vkWaitForFences(device, 1, &fences[i], VK_TRUE, 5'000'000'000ull) == VK_SUCCESS ? VK_SUCCESS : VK_ERROR_UNKNOWN, "frame fence");
    uint32_t image = 0;
    VkResult r = vkAcquireNextImageKHR(device, chain, 5'000'000'000ull, acquired[i], VK_NULL_HANDLE, &image);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return r == VK_TIMEOUT ? VK_ERROR_UNKNOWN : r;
    vkResetFences(device, 1, &fences[i]);
    std::memcpy(mapped + 256 * i, &frame, sizeof(frame));
    const VkCommandBuffer list = commands[i];
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vkBeginCommandBuffer(list, &begin), "begin");
    vkCmdBindDescriptorSets(list, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &sets[i], 0, nullptr);
    const VkViewport view{0, float(height), float(width), -float(height), 0, 1};  // y up, as Direct3D
    const VkRect2D area{{0, 0}, {width, height}};
    vkCmdSetViewport(list, 0, 1, &view);
    vkCmdSetScissor(list, 0, 1, &area);
    Move(list, color.image, kColor, kUndefined, kAttachment);
    if (velocity) Move(list, motion.image, kMotion, kUndefined, kAttachment);
    Move(list, depth.image, kDepth, kUndefined, kDepthLayout);
    const auto attachment = [](VkImageView v, VkImageLayout l) {
      VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      a.imageView = v;
      a.imageLayout = l;
      a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      return a;
    };
    VkRenderingAttachmentInfo colors[2]{attachment(color.view, kAttachment), attachment(motion.view, kAttachment)};
    colors[0].clearValue.color = {{0.4f, 0.6f, 0.9f, 1}};
    auto z = attachment(depth.view, kDepthLayout);
    z.clearValue.depthStencil.depth = 1;
    VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO};
    pass.renderArea = area;
    pass.layerCount = 1;
    pass.colorAttachmentCount = velocity ? 2 : 1;
    pass.pColorAttachments = colors;
    pass.pDepthAttachment = &z;
    vkCmdBeginRendering(list, &pass);
    vkCmdBindPipeline(list, VK_PIPELINE_BIND_POINT_GRAPHICS, scene);
    for (uint32_t n = 0; n < kDraws; ++n) vkCmdDraw(list, 36, kPerDraw, 0, n * kPerDraw);
    vkCmdEndRendering(list);
    Move(list, color.image, kColor, kAttachment, kRead);
    if (velocity) Move(list, motion.image, kMotion, kAttachment, kRead);
    Move(list, depth.image, kDepth, kDepthLayout, kRead);
    Move(list, backs[image], kBack, kUndefined, kAttachment);
    auto back = attachment(back_views[image], kAttachment);
    pass.colorAttachmentCount = 1;
    pass.pColorAttachments = &back;
    pass.pDepthAttachment = nullptr;
    vkCmdBeginRendering(list, &pass);
    vkCmdBindPipeline(list, VK_PIPELINE_BIND_POINT_GRAPHICS, post);
    vkCmdDraw(list, 3, 1, 0, 0);
    vkCmdEndRendering(list);
    Move(list, backs[image], kBack, kAttachment, kPresent);
    Check(vkEndCommandBuffer(list), "end");
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = submit.commandBufferCount = submit.signalSemaphoreCount = 1;
    submit.pWaitSemaphores = &acquired[i];
    submit.pWaitDstStageMask = &stage;
    submit.pCommandBuffers = &list;
    submit.pSignalSemaphores = &rendered[image];
    Check(vkQueueSubmit(queue, 1, &submit, fences[i]), "submit");
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = present.swapchainCount = 1;
    present.pWaitSemaphores = &rendered[image];
    present.pSwapchains = &chain;
    present.pImageIndices = &image;
    return vkQueuePresentKHR(queue, &present);
  }
  void Clear() {
    VK_D(vkDeviceWaitIdle); VK_D(vkDestroyImageView);
    vkDeviceWaitIdle(device);
    for (VkImageView v : back_views) vkDestroyImageView(device, v, nullptr);
    back_views.clear();
    Drop(color);
    Drop(motion);
    Drop(depth);
  }
  void Stop() {
    Clear();
    VK_D(vkDestroySwapchainKHR); VK_D(vkDestroyDevice);
    VK_I(vkDestroySurfaceKHR); VK_I(vkDestroyInstance);
    vkDestroySwapchainKHR(device, chain, nullptr);
    vkDestroyDevice(device, nullptr);  // what it still owns goes with it: a test, not a leak that matters
    vkDestroySurfaceKHR(instance, surface, nullptr);
    vkDestroyInstance(instance, nullptr);
  }
};
LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM a, LPARAM b) {
  if (m == WM_CLOSE) return 0;
  return DefWindowProcW(w, m, a, b);
}
}  // namespace

int main(int argc, char** argv) {
  double seconds = 10;
  bool resize = false, orderly = true;
  int many = 0;
  static App app;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--velocity")) app.velocity = true;
    else if (!std::strcmp(argv[i], "--resize")) resize = true;
    else if (!std::strcmp(argv[i], "--resizes")) resize = true, many = std::atoi(argv[++i]);  // that many, one each 1.4 s
    else if (!std::strcmp(argv[i], "--abrupt")) orderly = false;  // ends without letting go of anything
    else seconds = std::atof(argv[i]);
  }
  AddVectoredExceptionHandler(0, &Crashed);
  timeBeginPeriod(1);  // imported as games do: winmm.dll is the standalone's usual name in a Vulkan game
  WNDCLASSW c{};
  c.lpfnWndProc = &Proc;
  c.hInstance = GetModuleHandleW(nullptr);
  c.lpszClassName = L"scene_vk_app";
  RegisterClassW(&c);
  const auto rect_for = [](uint32_t w, uint32_t h) {
    RECT r{0, 0, LONG(w), LONG(h)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    return r;
  };
  const RECT rect = rect_for(app.width, app.height);
  app.window = CreateWindowExW(WS_EX_TOPMOST, c.lpszClassName, L"scene_vk_app", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60 + int(GetCurrentProcessId() % 16) * 40, 60 + int(GetCurrentProcessId() % 7) * 40, rect.right - rect.left,
                               rect.bottom - rect.top, nullptr, nullptr, c.hInstance, nullptr);
  SetForegroundWindow(app.window);
  assume_focus::Install(app.window);
  app.Start();
  const auto start = std::chrono::steady_clock::now();
  unsigned frames = 0;
  int resizes = 0;
  VkResult last = VK_SUCCESS;
  double before = 0;
  for (;;) {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (t >= seconds) break;
    if (resize && (many ? resizes < many && t > 5 + 1.4 * resizes : resizes < 2 && t > seconds * (resizes + 1) / 3)) {
      ++resizes;
      const RECT r = rect_for(many ? (resizes % 3 == 1 ? 1600 : resizes % 3 == 2 ? 960 : 1280) : resizes == 1 ? 1600 : 1280,
                              many ? (resizes % 3 == 1 ? 900 : resizes % 3 == 2 ? 540 : 720) : resizes == 1 ? 900 : 720);
      SetWindowPos(app.window, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
      last = VK_ERROR_OUT_OF_DATE_KHR;
    }
    if (last == VK_ERROR_OUT_OF_DATE_KHR || (last == VK_SUBOPTIMAL_KHR && resize)) {
      app.Clear();
      app.Targets();
    }
    Frame frame{};
    XMStoreFloat4x4(&frame.vp, View(t, app.width, app.height));
    XMStoreFloat4x4(&frame.prev, View(before, app.width, app.height));
    frame.size[0] = float(app.width);
    frame.size[1] = float(app.height);
    before = t;
    last = app.Draw(frame);
    if (last < 0 && last != VK_ERROR_OUT_OF_DATE_KHR) break;
    ++frames;
  }
  std::printf("scene_vk_app: frames %u, last present %d\n", frames, int(last));
  std::fflush(stdout);
  if (orderly) {
    app.Stop();
    DestroyWindow(app.window);
  }
  ExitProcess(last < 0 ? 1 : 0);
}
