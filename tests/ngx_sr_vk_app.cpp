// SPDX-License-Identifier: MIT
// 1.13.1: a Vulkan game that calls DLSS Super Resolution straight through NGX, without Streamline, and that
// creates a D3D12 device first to look at the GPU -- what RDR2 does in Vulkan. The Vulkan counterpart of
// ngx_sr_app.cpp: moving bars at half resolution, NVIDIA's real DLSS SR (nvngx_dlss.dll beside the exe)
// through the driver's _nvngx.dll, and the upscaled image on a Vulkan swap chain.
//
//   ngx_sr_vk_app.exe [seconds=10] [--d3d12-probe] [--d3d12-keep] [--vulkan-probe] [--assume-focus] [--verbose]
//
//   --d3d12-probe   a D3D12 device is created and released before Vulkan starts
//   --d3d12-keep    the same, but the device stays for the whole run
//   --assume-focus  GetForegroundWindow answers this window in this process (nobody at the machine)
//   --vulkan-probe  a Vulkan instance and device without a swap chain come and go before the game's own
//
// Prints "ngx_sr_vk_app: frames N evaluated N presented N" and exits 0 when DLSS SR ran on every frame;
// exit 77 when this machine has no Vulkan, NGX or DLSS SR.
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <mmsystem.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include <sl.h>
#include <sl_dlss_g.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_vk.h>
#include "assume_focus.hpp"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
[[noreturn]] void Fail(const char* what, long code = 0, int exit_code = 1) {
  std::printf("ngx_sr_vk_app: FAIL %s (0x%08lx)\n", what, static_cast<unsigned long>(code));
  std::fflush(stdout);
  ExitProcess(exit_code);
}
bool g_verbose = false;
void Step(const char* what) {
  if (!g_verbose) return;
  std::printf("ngx_sr_vk_app: %s\n", what);
  std::fflush(stdout);
}
void Check(VkResult r, const char* what) {
  if (r < 0) Fail(what, r);
}
// As in ngx_sr_app.cpp: DLSS-G stops while the window is not focused.
void TakeFocus(HWND window) {
  const HWND foreground = GetForegroundWindow();
  if (foreground == window) return;
  const DWORD other = GetWindowThreadProcessId(foreground, nullptr), self = GetCurrentThreadId();
  if (other && other != self) AttachThreadInput(self, other, TRUE);
  keybd_event(VK_MENU, 0, 0, 0);
  ShowWindow(window, SW_MINIMIZE);
  ShowWindow(window, SW_RESTORE);
  BringWindowToTop(window);
  SetForegroundWindow(window);
  SetFocus(window);
  keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
  if (other && other != self) AttachThreadInput(self, other, FALSE);
}
LONG WINAPI Crash(EXCEPTION_POINTERS* e) {
  HMODULE m = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(e->ExceptionRecord->ExceptionAddress), &m);
  wchar_t name[MAX_PATH]{};
  if (m) GetModuleFileNameW(m, name, MAX_PATH);
  std::printf("ngx_sr_vk_app: CRASH 0x%08lx in %ls+0x%llx\n", e->ExceptionRecord->ExceptionCode,
              m ? std::filesystem::path(name).filename().c_str() : L"?",
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress) -
                                              reinterpret_cast<uintptr_t>(m)));
  std::fflush(stdout);
  return EXCEPTION_CONTINUE_SEARCH;
}
std::filesystem::path FindNgxCore() {
  wchar_t path[MAX_PATH]{};
  DWORD size = sizeof(path);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ,
                   nullptr, path, &size) == ERROR_SUCCESS) {
    const auto candidate = std::filesystem::path(path) / L"_nvngx.dll";
    if (std::filesystem::exists(candidate)) return candidate;
  }
  std::filesystem::path newest;
  std::filesystem::file_time_type newest_time{};
  std::error_code ec;
  for (const auto& entry :
       std::filesystem::directory_iterator(L"C:\\Windows\\System32\\DriverStore\\FileRepository", ec)) {
    if (entry.path().filename().wstring().rfind(L"nv_dispi.inf_amd64_", 0) != 0) continue;
    const auto candidate = entry.path() / L"_nvngx.dll";
    if (!std::filesystem::exists(candidate)) continue;
    const auto time = std::filesystem::last_write_time(candidate, ec);
    if (newest.empty() || time > newest_time) newest = candidate, newest_time = time;
  }
  return newest;
}

PFN_vkGetInstanceProcAddr gipa = nullptr;
PFN_vkGetDeviceProcAddr gdpa = nullptr;
VkInstance instance = VK_NULL_HANDLE;
VkDevice device = VK_NULL_HANDLE;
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
#define VK_I(name) const auto name = Inst<PFN_##name>(#name)
#define VK_D(name) const auto name = Dev<PFN_##name>(#name)

VkInstance MakeInstance() {
  const auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "ngx_sr_vk_app";
  app.apiVersion = VK_API_VERSION_1_3;
  const char* names[] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
  VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  info.pApplicationInfo = &app;
  info.enabledExtensionCount = 2;
  info.ppEnabledExtensionNames = names;
  VkInstance made = VK_NULL_HANDLE;
  if (!create || create(&info, nullptr, &made) != VK_SUCCESS) Fail("vkCreateInstance", 0, 77);
  return made;
}
VkPhysicalDevice PickNvidia() {
  VK_I(vkEnumeratePhysicalDevices);
  VK_I(vkGetPhysicalDeviceProperties);
  uint32_t count = 0;
  vkEnumeratePhysicalDevices(instance, &count, nullptr);
  std::vector<VkPhysicalDevice> all(count);
  vkEnumeratePhysicalDevices(instance, &count, all.data());
  for (VkPhysicalDevice p : all) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(p, &props);
    if (props.vendorID == 0x10de) return p;
  }
  Fail("no NVIDIA Vulkan device", 0, 77);
}
VkDevice MakeDevice(VkPhysicalDevice physical, uint32_t family, bool swapchain) {
  VK_I(vkCreateDevice);
  VK_I(vkEnumerateDeviceExtensionProperties);
  uint32_t count = 0;
  vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
  std::vector<VkExtensionProperties> have(count);
  vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, have.data());
  std::vector<const char*> names;
  // What DLSS SR needs on Vulkan, as a game asks for it.
  for (const char* name : {"VK_KHR_swapchain", "VK_NVX_binary_import", "VK_NVX_image_view_handle", "VK_KHR_push_descriptor"}) {
    if (!swapchain && !strcmp(name, "VK_KHR_swapchain")) continue;
    for (const auto& e : have)
      if (!strcmp(e.extensionName, name)) names.push_back(name);
  }
  const float priority = 1.f;
  VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  queue.queueFamilyIndex = family;
  queue.queueCount = 1;
  queue.pQueuePriorities = &priority;
  VkPhysicalDeviceVulkan12Features features12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  features12.bufferDeviceAddress = VK_TRUE;
  VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  info.pNext = &features12;
  info.queueCreateInfoCount = 1;
  info.pQueueCreateInfos = &queue;
  info.enabledExtensionCount = static_cast<uint32_t>(names.size());
  info.ppEnabledExtensionNames = names.data();
  VkDevice made = VK_NULL_HANDLE;
  Check(vkCreateDevice(physical, &info, nullptr, &made), "vkCreateDevice");
  return made;
}

struct Image {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format{};
  uint32_t width = 0, height = 0;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};
constexpr VkImageSubresourceRange kColor{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
}  // namespace

int main(int argc, char** argv) {
  double seconds = 10;
  bool probe = false, keep = false, vulkan_probe = false, assume = false;
  const uint32_t width = 1280, height = 720, render_width = width / 2, render_height = height / 2;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--d3d12-probe") probe = true;
    else if (a == "--d3d12-keep") probe = keep = true;
    else if (a == "--vulkan-probe") vulkan_probe = true;
    else if (a == "--assume-focus") assume = true;
    else if (a == "--verbose") g_verbose = true;
    else seconds = std::stod(a);
  }
  SetUnhandledExceptionFilter(Crash);

  // Imported as RDR2 does: winmm.dll is the standalone's usual name there, and vulkan-1.dll is mapped from the start.
  timeBeginPeriod(1);
  const HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
  if (!loader) Fail("vulkan-1.dll", GetLastError(), 77);
  ComPtr<IDXGIFactory4> factory;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) Fail("factory");
  ComPtr<ID3D12Device> d3d12;
  if (probe) {
    ComPtr<IDXGIFactory6> factory6;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(factory.As(&factory6)))
      factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d12)))) Fail("D3D12 device");
    Step("D3D12 probe device created");
    Sleep(1000);
    if (!keep) d3d12.Reset();
  }

  gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
  const auto graphics_family = [](VkPhysicalDevice physical) {
    VK_I(vkGetPhysicalDeviceQueueFamilyProperties);
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    for (uint32_t i = 0; i < count; ++i)
      if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) return i;
    Fail("no graphics queue family");
  };
  if (vulkan_probe) {
    instance = MakeInstance();
    const VkPhysicalDevice p = PickNvidia();
    const VkDevice d = MakeDevice(p, graphics_family(p), false);
    VK_I(vkDestroyDevice);
    VK_I(vkDestroyInstance);
    vkDestroyDevice(d, nullptr);
    vkDestroyInstance(instance, nullptr);
    Step("Vulkan probe device came and went");
  }

  instance = MakeInstance();
  Step("instance");
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"NgxSrVkApp";
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassW(&wc);
  RECT rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
  AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  HWND window = CreateWindowW(wc.lpszClassName, L"NGX DLSS SR app (Vulkan)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40,
                              rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, wc.hInstance, nullptr);
  if (!assume) TakeFocus(window);
  else if (!assume_focus::Install(window)) Fail("--assume-focus");
  VK_I(vkCreateWin32SurfaceKHR);
  VK_I(vkGetPhysicalDeviceSurfaceSupportKHR);
  VK_I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
  VK_I(vkGetPhysicalDeviceMemoryProperties);
  gdpa = Inst<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
  VkWin32SurfaceCreateInfoKHR surface_info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
  surface_info.hinstance = wc.hInstance;
  surface_info.hwnd = window;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  Check(vkCreateWin32SurfaceKHR(instance, &surface_info, nullptr, &surface), "surface");

  const VkPhysicalDevice physical = PickNvidia();
  const uint32_t family = graphics_family(physical);
  VkBool32 presents = VK_FALSE;
  vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &presents);
  if (!presents) Fail("the graphics family does not present");
  device = MakeDevice(physical, family, true);
  Step("device");
  VK_D(vkGetDeviceQueue);
  VK_D(vkCreateSwapchainKHR);
  VK_D(vkGetSwapchainImagesKHR);
  VK_D(vkDestroySwapchainKHR);
  VK_D(vkAcquireNextImageKHR);
  VK_D(vkQueuePresentKHR);
  VK_D(vkCreateImage);
  VK_D(vkGetImageMemoryRequirements);
  VK_D(vkAllocateMemory);
  VK_D(vkBindImageMemory);
  VK_D(vkCreateImageView);
  VK_D(vkCreateCommandPool);
  VK_D(vkAllocateCommandBuffers);
  VK_D(vkBeginCommandBuffer);
  VK_D(vkEndCommandBuffer);
  VK_D(vkResetCommandBuffer);
  VK_D(vkCmdPipelineBarrier);
  VK_D(vkCmdClearColorImage);
  VK_D(vkCmdCopyBufferToImage);
  VK_D(vkCmdCopyImage);
  VK_D(vkCreateBuffer);
  VK_D(vkGetBufferMemoryRequirements);
  VK_D(vkBindBufferMemory);
  VK_D(vkMapMemory);
  VK_D(vkQueueSubmit);
  VK_D(vkCreateSemaphore);
  VK_D(vkCreateFence);
  VK_D(vkWaitForFences);
  VK_D(vkResetFences);
  VK_D(vkDeviceWaitIdle);

  VkQueue queue = VK_NULL_HANDLE;
  vkGetDeviceQueue(device, family, 0, &queue);
  VkSurfaceCapabilitiesKHR caps{};
  vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
  VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  sc.surface = surface;
  sc.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
  sc.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
  sc.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  sc.imageExtent = {width, height};
  sc.imageArrayLayers = 1;
  sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  sc.preTransform = caps.currentTransform;
  sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  sc.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
  sc.clipped = VK_TRUE;
  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  Check(vkCreateSwapchainKHR(device, &sc, nullptr, &swapchain), "swap chain");
  uint32_t image_count = 0;
  Check(vkGetSwapchainImagesKHR(device, swapchain, &image_count, nullptr), "swap chain images");
  std::vector<VkImage> backbuffers(image_count);
  Check(vkGetSwapchainImagesKHR(device, swapchain, &image_count, backbuffers.data()), "swap chain images");
  Step("swap chain");

  VkPhysicalDeviceMemoryProperties memory{};
  vkGetPhysicalDeviceMemoryProperties(physical, &memory);
  const auto memory_type = [&](uint32_t bits, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    Fail("memory type");
  };
  const auto make_image = [&](uint32_t w, uint32_t h, VkFormat format) {
    Image r;
    r.format = format;
    r.width = w;
    r.height = h;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {w, h, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    Check(vkCreateImage(device, &info, nullptr, &r.image), "image");
    VkMemoryRequirements need{};
    vkGetImageMemoryRequirements(device, r.image, &need);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = need.size;
    allocate.memoryTypeIndex = memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Check(vkAllocateMemory(device, &allocate, nullptr, &r.memory), "image memory");
    Check(vkBindImageMemory(device, r.image, r.memory, 0), "bind image");
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = r.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = kColor;
    Check(vkCreateImageView(device, &view, nullptr, &r.view), "image view");
    return r;
  };
  Image color = make_image(render_width, render_height, VK_FORMAT_R8G8B8A8_UNORM);
  Image depth = make_image(render_width, render_height, VK_FORMAT_R32_SFLOAT);
  Image motion = make_image(render_width, render_height, VK_FORMAT_R16G16_SFLOAT);
  Image output = make_image(width, height, VK_FORMAT_R8G8B8A8_UNORM);

  // The scene, written by the CPU: one pattern wider than the image, copied from a moving offset.
  constexpr uint32_t kPeriod = 64;
  const uint32_t pattern_width = render_width + kPeriod;
  VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  buffer_info.size = VkDeviceSize(pattern_width) * render_height * 4;
  buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer pattern = VK_NULL_HANDLE;
  Check(vkCreateBuffer(device, &buffer_info, nullptr, &pattern), "buffer");
  VkMemoryRequirements need{};
  vkGetBufferMemoryRequirements(device, pattern, &need);
  VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocate.allocationSize = need.size;
  allocate.memoryTypeIndex =
      memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkDeviceMemory pattern_memory = VK_NULL_HANDLE;
  Check(vkAllocateMemory(device, &allocate, nullptr, &pattern_memory), "buffer memory");
  Check(vkBindBufferMemory(device, pattern, pattern_memory, 0), "bind buffer");
  uint32_t* pixels = nullptr;
  Check(vkMapMemory(device, pattern_memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&pixels)), "map");
  for (uint32_t y = 0; y < render_height; ++y)
    for (uint32_t x = 0; x < pattern_width; ++x)
      pixels[size_t(y) * pattern_width + x] =
          0xff000000u | (y * 255 / render_height) << 16 | 0x6000u | ((x % kPeriod) < kPeriod / 2 ? 0xf0u : 0x40u);

  VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = family;
  VkCommandPool pool = VK_NULL_HANDLE;
  Check(vkCreateCommandPool(device, &pool_info, nullptr, &pool), "command pool");
  VkCommandBufferAllocateInfo command_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  command_info.commandPool = pool;
  command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  command_info.commandBufferCount = 1;
  VkCommandBuffer command = VK_NULL_HANDLE;
  Check(vkAllocateCommandBuffers(device, &command_info, &command), "command buffer");
  VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  VkSemaphore acquired = VK_NULL_HANDLE;
  Check(vkCreateSemaphore(device, &semaphore_info, nullptr, &acquired), "semaphore");
  std::vector<VkSemaphore> rendered(image_count);
  for (auto& s : rendered) Check(vkCreateSemaphore(device, &semaphore_info, nullptr, &s), "semaphore");
  VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence = VK_NULL_HANDLE;
  Check(vkCreateFence(device, &fence_info, nullptr, &fence), "fence");

  const auto barrier = [&](VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = kColor;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &b);
  };
  const auto to = [&](Image& image, VkImageLayout layout) {
    barrier(image.image, image.layout, layout);
    image.layout = layout;
  };
  const auto begin = [&] {
    Check(vkResetCommandBuffer(command, 0), "reset");
    VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vkBeginCommandBuffer(command, &info), "begin");
  };
  const auto submit = [&](VkSemaphore wait, VkSemaphore signal) {
    Check(vkEndCommandBuffer(command), "end");
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    info.waitSemaphoreCount = wait ? 1 : 0;
    info.pWaitSemaphores = &wait;
    info.pWaitDstStageMask = &stage;
    info.commandBufferCount = 1;
    info.pCommandBuffers = &command;
    info.signalSemaphoreCount = signal ? 1 : 0;
    info.pSignalSemaphores = &signal;
    Check(vkQueueSubmit(queue, 1, &info, fence), "submit");
  };
  const auto wait_gpu = [&] {
    Check(vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000ull), "wait");
    Check(vkResetFences(device, 1, &fence), "reset fence");
  };

  // NGX, the way a game's static library reaches it.
  const auto core = FindNgxCore();
  if (core.empty()) Fail("no _nvngx.dll (not an NVIDIA driver)", 0, 77);
  const HMODULE ngx = LoadLibraryW(core.c_str());
  if (!ngx) Fail("LoadLibrary _nvngx.dll", GetLastError(), 77);
  // The driver's export: the SDK's NVSDK_NGX_VULKAN_Init_with_ProjectID with the version before the feature info.
  using InitFn = NVSDK_NGX_Result(NVSDK_CONV*)(const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, VkInstance,
                                               VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr,
                                               NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
  const auto init = reinterpret_cast<InitFn>(GetProcAddress(ngx, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext"));
  const auto init_old = reinterpret_cast<NVSDK_NGX_Result(NVSDK_CONV*)(
      const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
      NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*)>(GetProcAddress(ngx, "NVSDK_NGX_VULKAN_Init_ProjectID"));
  const auto capabilities = reinterpret_cast<decltype(&NVSDK_NGX_VULKAN_GetCapabilityParameters)>(
      GetProcAddress(ngx, "NVSDK_NGX_VULKAN_GetCapabilityParameters"));
  const auto create = reinterpret_cast<decltype(&NVSDK_NGX_VULKAN_CreateFeature1)>(
      GetProcAddress(ngx, "NVSDK_NGX_VULKAN_CreateFeature1"));
  const auto evaluate = reinterpret_cast<decltype(&NVSDK_NGX_VULKAN_EvaluateFeature)>(
      GetProcAddress(ngx, "NVSDK_NGX_VULKAN_EvaluateFeature"));
  if ((!init && !init_old) || !capabilities || !create || !evaluate) Fail("NGX Vulkan exports", 0, 77);
  wchar_t exe[MAX_PATH]{};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  const std::wstring folder = std::filesystem::path(exe).parent_path().wstring();
  const wchar_t* paths[] = {folder.c_str()};
  NVSDK_NGX_FeatureCommonInfo common{};
  common.PathListInfo.Path = paths;
  common.PathListInfo.Length = 1;
  constexpr char kProject[] = "6f1b7a3e-1d2c-4e5f-9a8b-0c1d2e3f4a5b";
  NVSDK_NGX_Result result =
      init ? init(kProject, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", folder.c_str(), instance, physical, device, gipa, gdpa,
                  NVSDK_NGX_Version_API, &common)
           : init_old(kProject, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", folder.c_str(), instance, physical, device,
                      NVSDK_NGX_Version_API, &common);
  if (NVSDK_NGX_FAILED(result)) Fail("NGX init", result, 77);
  Step("NGX init");
  NVSDK_NGX_Parameter* params = nullptr;
  result = capabilities(&params);
  if (NVSDK_NGX_FAILED(result) || params == nullptr) Fail("NGX capability parameters", result, 77);
  int available = 0;
  params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
  if (!available) Fail("DLSS SR not available (nvngx_dlss.dll beside the exe?)", 0, 77);

  begin();
  for (Image* image : {&color, &depth, &motion, &output}) to(*image, VK_IMAGE_LAYOUT_GENERAL);
  params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
  params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
  params->Set(NVSDK_NGX_Parameter_Width, render_width);
  params->Set(NVSDK_NGX_Parameter_Height, render_height);
  params->Set(NVSDK_NGX_Parameter_OutWidth, width);
  params->Set(NVSDK_NGX_Parameter_OutHeight, height);
  params->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxPerf));
  params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, static_cast<int>(NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
  NVSDK_NGX_Handle* dlss = nullptr;
  result = create(device, command, NVSDK_NGX_Feature_SuperSampling, params, &dlss);
  if (NVSDK_NGX_FAILED(result) || dlss == nullptr) Fail("DLSS SR CreateFeature", result, 77);
  submit(VK_NULL_HANDLE, VK_NULL_HANDLE);
  wait_gpu();
  Step("DLSS SR created");

  const auto resource = [](const Image& image, bool write) {
    NVSDK_NGX_Resource_VK r{};
    r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    r.Resource.ImageViewInfo.ImageView = image.view;
    r.Resource.ImageViewInfo.Image = image.image;
    r.Resource.ImageViewInfo.SubresourceRange = kColor;
    r.Resource.ImageViewInfo.Format = image.format;
    r.Resource.ImageViewInfo.Width = image.width;
    r.Resource.ImageViewInfo.Height = image.height;
    r.ReadWrite = write;
    return r;
  };
  uint64_t frames = 0, evaluated = 0, presented = 0;
  // What DLSS-G itself says, when an add-on runs Streamline in this process.
  const auto dlssg_status = [] {
    static PFun_slDLSSGGetState* get = nullptr;
    if (!get) {
      const HMODULE interposer = GetModuleHandleW(L"sl.interposer.dll");
      const auto find = interposer ? reinterpret_cast<PFun_slGetFeatureFunction*>(GetProcAddress(interposer, "slGetFeatureFunction"))
                                   : nullptr;
      void* fn = nullptr;
      if (!find || find(sl::kFeatureDLSS_G, "slDLSSGGetState", fn) != sl::Result::eOk) return;
      get = reinterpret_cast<PFun_slDLSSGGetState*>(fn);
    }
    sl::DLSSGState state{};
    if (get && get(sl::ViewportHandle{0}, state, nullptr) == sl::Result::eOk)
      std::printf("ngx_sr_vk_app: DLSS-G status 0x%x, frames presented per game frame %u\n",
                  static_cast<unsigned>(state.status), state.numFramesActuallyPresented);
  };
  constexpr uint32_t kSpeed = 4;
  const auto start = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < seconds) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (frames % 120 == 0 && !assume) TakeFocus(window);
    uint32_t index = 0;
    const VkResult acquire = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) Fail("acquire", acquire);
    begin();
    for (Image* image : {&color, &depth, &motion}) to(*image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const uint32_t offset = kPeriod - static_cast<uint32_t>(frames * kSpeed % kPeriod);
    VkBufferImageCopy copy{};
    copy.bufferOffset = VkDeviceSize(offset) * 4;
    copy.bufferRowLength = pattern_width;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {render_width, render_height - 1, 1};
    vkCmdCopyBufferToImage(command, pattern, color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    const VkClearColorValue half{{0.5f, 0.f, 0.f, 0.f}}, moved{{-float(kSpeed), 0.f, 0.f, 0.f}};
    vkCmdClearColorImage(command, depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &half, 1, &kColor);
    vkCmdClearColorImage(command, motion.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &moved, 1, &kColor);
    for (Image* image : {&color, &depth, &motion}) to(*image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to(output, VK_IMAGE_LAYOUT_GENERAL);

    NVSDK_NGX_Resource_VK c = resource(color, false), d = resource(depth, false), m = resource(motion, false),
                          o = resource(output, true);
    params->Set(NVSDK_NGX_Parameter_Color, static_cast<void*>(&c));
    params->Set(NVSDK_NGX_Parameter_Output, static_cast<void*>(&o));
    params->Set(NVSDK_NGX_Parameter_Depth, static_cast<void*>(&d));
    params->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<void*>(&m));
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.f);
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.f);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
    params->Set(NVSDK_NGX_Parameter_Reset, frames == 0 ? 1 : 0);
    params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, render_width);
    params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, render_height);
    result = evaluate(command, dlss, params, nullptr);
    if (NVSDK_NGX_SUCCEED(result)) ++evaluated;
    else if (frames == 0) std::printf("ngx_sr_vk_app: evaluate failed 0x%08x\n", static_cast<unsigned>(result));

    to(output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(backbuffers[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.extent = {width, height, 1};
    vkCmdCopyImage(command, output.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, backbuffers[index],
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit);
    barrier(backbuffers[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    submit(acquired, rendered[index]);
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &rendered[index];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &index;
    const VkResult shown = vkQueuePresentKHR(queue, &present);
    if (shown == VK_SUCCESS || shown == VK_SUBOPTIMAL_KHR) ++presented;
    else if (frames < 3) std::printf("ngx_sr_vk_app: present failed %d\n", int(shown));
    wait_gpu();
    ++frames;
    if (frames % 200 == 0) dlssg_status();
  }
  vkDeviceWaitIdle(device);
  vkDestroySwapchainKHR(device, swapchain, nullptr);  // Streamline's present thread ends here
  std::printf("ngx_sr_vk_app: focused at the end %d\n", GetForegroundWindow() == window ? 1 : 0);
  std::printf("ngx_sr_vk_app: frames %llu evaluated %llu presented %llu (%ux%u from %ux%u)\n",
              static_cast<unsigned long long>(frames), static_cast<unsigned long long>(evaluated),
              static_cast<unsigned long long>(presented), width, height, render_width, render_height);
  std::fflush(stdout);
  if (const auto release = reinterpret_cast<decltype(&NVSDK_NGX_VULKAN_ReleaseFeature)>(
          GetProcAddress(ngx, "NVSDK_NGX_VULKAN_ReleaseFeature")))
    release(dlss);
  // Before the device goes: NGX keeps threads and CUDA objects of it. (The driver's Shutdown1 takes another
  // signature than the SDK's.)
  if (const auto shutdown = reinterpret_cast<NVSDK_NGX_Result(NVSDK_CONV*)()>(
          GetProcAddress(ngx, "NVSDK_NGX_VULKAN_Shutdown")))
    shutdown();
  VK_I(vkDestroyDevice);
  VK_I(vkDestroySurfaceKHR);
  VK_I(vkDestroyInstance);
  vkDestroyDevice(device, nullptr);
  vkDestroySurfaceKHR(instance, surface, nullptr);
  vkDestroyInstance(instance, nullptr);
  Step("device and instance destroyed");
  ExitProcess(frames > 0 && evaluated == frames && presented == frames ? 0 : 1);
}
