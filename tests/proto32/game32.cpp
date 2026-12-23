// SPDX-License-Identifier: MIT
// 32-bit prototype, stage 0: the game's half, a 32-bit Vulkan renderer as DXVK makes one of a DirectX 9 game. It draws
// boxes that move over a grid, with their depth and motion vectors, into textures of the 64-bit helper's.
//   game32.exe --helper <exe> --streamline <folder> --log <file> [--mode direct|child|overlay] [--fps 60] [--seconds 10]
//              [--size 1280x720] [--generate 0|1] [--script] [--kill-game N] [--kill-helper N] [--shot <file.bmp>]
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include "link.h"
#include <vulkan/vulkan.h>
#include <mmsystem.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>
using namespace proto32;
#define VK_ALL(X) \
  X(vkGetDeviceQueue) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) \
  X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
  X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdBeginRendering) \
  X(vkCmdEndRendering) X(vkCmdClearAttachments) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkQueueSubmit) X(vkDeviceWaitIdle) \
  X(vkCreateSemaphore) X(vkImportSemaphoreWin32HandleKHR) X(vkGetMemoryWin32HandlePropertiesKHR) X(vkWaitSemaphores) X(vkDestroySemaphore)
#define X(name) PFN_##name name;
VK_ALL(X)
#undef X
namespace {
FILE* gLog;
void Log(const char* format, ...) { va_list a; va_start(a, format); std::vfprintf(gLog, format, a); va_end(a); std::fputc('\n', gLog); std::fflush(gLog); }
[[noreturn]] void Fail(const char* what, int64_t code = 0) { char t[160]; sprintf_s(t, "%s (%lld)", what, code); throw std::runtime_error(t); }
void Check(VkResult r, const char* what) { if (r != VK_SUCCESS) Fail(what, r); }
int64_t Now() { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
double Seconds(int64_t ticks) { static LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }(); return double(ticks) / double(f.QuadPart); }
bool gClosed = false; uint32_t gKeys = 0, gClicks = 0;
LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM p, LPARAM l) {
  if (m == WM_CLOSE) { gClosed = true; return 0; }
  if (m == WM_KEYDOWN) ++gKeys;
  if (m == WM_LBUTTONDOWN) ++gClicks;
  if (m == WM_ERASEBKGND) return 1;
  return DefWindowProcW(w, m, p, l);
}
struct Image { VkImage image = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
struct Game {
  VkInstance instance{}; VkPhysicalDevice physical{}; VkDevice device{}; VkQueue queue{}; uint32_t family = 0;
  VkPhysicalDeviceMemoryProperties memory{};
  VkSemaphore ready{}, released{};
  VkCommandPool pool{}; VkCommandBuffer commands[kSlots]{};
  struct Slot { Image color, motion, depth; } slots[kSlots];
  Image depth; VkBuffer buffer{}; VkDeviceMemory bufferMemory{};
  Shared* shared{}; HANDLE frame{}, done{}, helper{}; DWORD helperId = 0; HWND window{};
  uint32_t width = 0, height = 0; uint64_t number = 0;
  bool fresh = true;

  uint32_t Type(uint32_t bits, VkMemoryPropertyFlags want) { for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) if ((bits >> i & 1) && (memory.memoryTypes[i].propertyFlags & want) == want) return i; Fail("memory type"); }
  void Vulkan(uint8_t (&luid)[8]) {
    const HMODULE module = LoadLibraryW(L"vulkan-1.dll"); if (!module) Fail("vulkan-1.dll", GetLastError());
    const auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; info.pApplicationInfo = &app;
    Check(reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"))(&info, nullptr, &instance), "vkCreateInstance");
#define I(name) const auto name = reinterpret_cast<PFN_##name>(gipa(instance, #name))
    I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties2); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
    uint32_t count = 8; VkPhysicalDevice all[8]; vkEnumeratePhysicalDevices(instance, &count, all);
    for (uint32_t i = 0; i < count && !physical; ++i) {
      VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES}; VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
      vkGetPhysicalDeviceProperties2(all[i], &p);
      if (p.properties.vendorID == 0x10DE && id.deviceLUIDValid) { physical = all[i]; memcpy(luid, id.deviceLUID, 8); Log("%s, %zu-bit process", p.properties.deviceName, sizeof(void*) * 8); }
    }
    if (!physical) Fail("no NVIDIA card");
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    count = 16; VkQueueFamilyProperties families[16]; vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    const float priority = 1; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; q.queueFamilyIndex = family; q.queueCount = 1; q.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES}; v13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13}; v12.timelineSemaphore = VK_TRUE;
    const char* extensions[]{VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v12}; d.queueCreateInfoCount = 1; d.pQueueCreateInfos = &q; d.enabledExtensionCount = 2; d.ppEnabledExtensionNames = extensions;
    Check(vkCreateDevice(physical, &d, nullptr, &device), "vkCreateDevice");
#define X(name) name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name)); if (!name) Fail(#name);
    VK_ALL(X)
#undef X
    vkGetDeviceQueue(device, family, 0, &queue);
    VkCommandPoolCreateInfo p{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; p.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; p.queueFamilyIndex = family;
    Check(vkCreateCommandPool(device, &p, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; a.commandPool = pool; a.commandBufferCount = kSlots;
    Check(vkAllocateCommandBuffers(device, &a, commands), "command buffers");
  }
  // Waits as a present inside a game has to: what other processes send this thread's window is still answered.
  bool Pumped(HANDLE event, DWORD ms) {
    const HANDLE waits[]{event, helper}; const ULONGLONG until = GetTickCount64() + ms;
    for (;;) {
      const ULONGLONG now = GetTickCount64(); if (now >= until) return false;
      const DWORD got = MsgWaitForMultipleObjects(2, waits, FALSE, DWORD(until - now), QS_SENDMESSAGE);
      if (got == WAIT_OBJECT_0) return true;
      if (got == WAIT_OBJECT_0 + 1) return false;
      MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE | (QS_SENDMESSAGE << 16));
    }
  }
  bool Alive() { return WaitForSingleObject(helper, 0) == WAIT_TIMEOUT && !shared->failed.load(); }
  Image Make(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, HANDLE handle) {
    Image out;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO}; external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, handle ? &external : nullptr}; i.imageType = VK_IMAGE_TYPE_2D; i.format = format; i.extent = {width, height, 1}; i.mipLevels = i.arrayLayers = 1;
    i.samples = VK_SAMPLE_COUNT_1_BIT; i.usage = usage;
    Check(vkCreateImage(device, &i, nullptr, &out.image), "vkCreateImage");
    VkMemoryRequirements need; vkGetImageMemoryRequirements(device, out.image, &need);
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; dedicated.image = out.image;
    VkImportMemoryWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dedicated}; import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT; import.handle = handle;
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, handle ? static_cast<const void*>(&import) : &dedicated}; a.allocationSize = need.size;
    uint32_t bits = need.memoryTypeBits;
    if (handle) { VkMemoryWin32HandlePropertiesKHR p{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR}; Check(vkGetMemoryWin32HandlePropertiesKHR(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, handle, &p), "handle properties"); bits &= p.memoryTypeBits; }
    a.memoryTypeIndex = Type(bits, handle ? 0 : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Check(vkAllocateMemory(device, &a, nullptr, &out.memory), "vkAllocateMemory"); Check(vkBindImageMemory(device, out.image, out.memory, 0), "bind");
    VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; v.image = out.image; v.viewType = VK_IMAGE_VIEW_TYPE_2D; v.format = format; v.subresourceRange = {aspect, 0, 1, 0, 1};
    Check(vkCreateImageView(device, &v, nullptr, &out.view), "view");
    if (handle) CloseHandle(handle);
    return out;
  }
  void Drop(Image& i) { if (i.view) vkDestroyImageView(device, i.view, nullptr); if (i.image) vkDestroyImage(device, i.image, nullptr); if (i.memory) vkFreeMemory(device, i.memory, nullptr); i = {}; }
  static HANDLE Handle(uint64_t value) { return reinterpret_cast<HANDLE>(uintptr_t(value)); }
  bool Size(uint32_t w, uint32_t h) {
    vkDeviceWaitIdle(device);
    const uint32_t serial = shared->askSerial.load() + 1;
    shared->askWidth = w; shared->askHeight = h; shared->askSerial.store(serial); SetEvent(frame);
    for (int i = 0; shared->serial.load() != serial; ++i) { if (!Alive() || i > 200) return false; Pumped(done, 100); }
    for (auto& s : slots) { Drop(s.color); Drop(s.motion); Drop(s.depth); }
    Drop(depth); if (buffer) { vkDestroyBuffer(device, buffer, nullptr); vkFreeMemory(device, bufferMemory, nullptr); }
    width = w; height = h; fresh = true;
    for (uint32_t i = 0; i < kSlots; ++i) {
      const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      slots[i].color = Make(VK_FORMAT_R8G8B8A8_UNORM, usage, VK_IMAGE_ASPECT_COLOR_BIT, Handle(shared->textures[i].color));
      slots[i].motion = Make(VK_FORMAT_R16G16_SFLOAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, Handle(shared->textures[i].motion));
      slots[i].depth = Make(VK_FORMAT_R32_SFLOAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, Handle(shared->textures[i].depth));
    }
    depth = Make(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, nullptr);
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; b.size = VkDeviceSize(w) * h * 4; b.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    Check(vkCreateBuffer(device, &b, nullptr, &buffer), "buffer"); VkMemoryRequirements need; vkGetBufferMemoryRequirements(device, buffer, &need);
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize = need.size; a.memoryTypeIndex = Type(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Check(vkAllocateMemory(device, &a, nullptr, &bufferMemory), "buffer memory"); vkBindBufferMemory(device, buffer, bufferMemory, 0);
    return true;
  }
  VkSemaphore Fence(uint64_t handle) {
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO}; type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type}; VkSemaphore out; Check(vkCreateSemaphore(device, &info, nullptr, &out), "semaphore");
    VkImportSemaphoreWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR}; import.semaphore = out; import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT; import.handle = Handle(handle);
    Check(vkImportSemaphoreWin32HandleKHR(device, &import), "import fence"); return out;
  }
  void Start(const std::wstring& exe, const std::wstring& folder, const std::wstring& log, Mode mode, bool generate) {
    const uint32_t id = GetCurrentProcessId(); wchar_t name[64];
    Name(name, L"map", id); const HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name);
    shared = static_cast<Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared))); if (!shared) Fail("map", GetLastError());
    Name(name, L"frame", id); frame = CreateEventW(nullptr, FALSE, FALSE, name); Name(name, L"done", id); done = CreateEventW(nullptr, FALSE, FALSE, name);
    Vulkan(shared->luid);
    shared->mode = uint32_t(mode); shared->window = uint64_t(reinterpret_cast<uintptr_t>(window)); shared->generate = generate; shared->version = kVersion;
    std::wstring line = L"\"" + exe + L"\" " + std::to_wstring(id) + L" \"" + folder + L"\" \"" + log + L".helper.txt\"";
    STARTUPINFOW s{sizeof(s)}; PROCESS_INFORMATION p{};
    if (!CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &s, &p)) Fail("helper", GetLastError());
    CloseHandle(p.hThread); helper = p.hProcess; helperId = p.dwProcessId;
  }
  void Draw(double t, double before) {
    const uint32_t slot = uint32_t(number % kSlots); const VkCommandBuffer c = commands[slot]; auto& s = slots[slot];
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; Check(vkBeginCommandBuffer(c, &begin), "begin");
    const auto move = [&](VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
      VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; b.oldLayout = from; b.newLayout = to;
      b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = image; b.subresourceRange = {aspect, 0, 1, 0, 1};
      vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b); };
    for (VkImage i : {s.color.image, s.motion.image, s.depth.image}) move(i, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    move(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    const auto target = [](const Image& i) { VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}; a.imageView = i.view; a.imageLayout = VK_IMAGE_LAYOUT_GENERAL; a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE; return a; };
    VkRenderingAttachmentInfo colors[]{target(s.color), target(s.motion)}, z = target(depth); z.clearValue.depthStencil.depth = 1;
    colors[0].clearValue.color = {{0.10f, 0.12f, 0.18f, 1}};
    VkRenderingInfo r{VK_STRUCTURE_TYPE_RENDERING_INFO}; r.renderArea = {{0, 0}, {width, height}}; r.layerCount = 1; r.colorAttachmentCount = 2; r.pColorAttachments = colors; r.pDepthAttachment = &z;
    vkCmdBeginRendering(c, &r);
    const auto box = [&](double x, double y, double w, double h, float red, float green, float blue, double mx, double my, float d) {
      int x0 = int(x), y0 = int(y), x1 = int(x + w), y1 = int(y + h);
      x0 = x0 < 0 ? 0 : x0; y0 = y0 < 0 ? 0 : y0; x1 = x1 > int(width) ? int(width) : x1; y1 = y1 > int(height) ? int(height) : y1;
      if (x1 <= x0 || y1 <= y0) return;
      VkClearAttachment a[3]{}; a[0].aspectMask = a[1].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; a[1].colorAttachment = 1; a[2].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
      a[0].clearValue.color = {{red, green, blue, 1}}; a[1].clearValue.color = {{float(mx), float(my), 0, 0}}; a[2].clearValue.depthStencil = {d, 0};
      const VkClearRect rect{{{x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}}, 0, 1}; vkCmdClearAttachments(c, 3, a, 1, &rect); };
    for (uint32_t x = 0; x < width; x += 80) box(x, 0, 3, height, 0.25f, 0.28f, 0.35f, 0, 0, 0.99f);
    for (uint32_t y = 0; y < height; y += 80) box(0, y, width, 3, 0.25f, 0.28f, 0.35f, 0, 0, 0.99f);
    const double w = width, h = height;
    for (int i = 0; i < 6; ++i) {
      const auto at = [&](double time, double& x, double& y) { const double p = time * (0.6 + 0.13 * i) + i; x = (0.5 + 0.4 * std::sin(p)) * w - 60; y = (0.15 + 0.13 * i) * h + 0.05 * h * std::cos(p * 1.7) - 30; };
      double x, y, px, py; at(t, x, y); at(before, px, py);
      box(x, y, 120, 60, i % 3 == 0 ? 0.95f : 0.2f, i % 3 == 1 ? 0.85f : 0.3f, i % 3 == 2 ? 0.95f : 0.25f, px - x, py - y, 0.9f - 0.1f * float(i));
      box(x + 20, y + 20, 80, 20, 1, 1, 1, px - x, py - y, 0.9f - 0.1f * float(i));
    }
    vkCmdEndRendering(c);
    move(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{}; copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}; copy.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(c, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER}; b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; vkCmdCopyBufferToImage(c, buffer, s.depth.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    Check(vkEndCommandBuffer(c), "end");
  }
  // One frame. False: the helper has gone or does not answer.
  bool Frame(double t, double before) {
    ++number;
    while (shared->done.load() + 1 < number) if (!Pumped(done, 5000) && shared->done.load() + 1 < number) return false;
    const uint32_t slot = uint32_t(number % kSlots);
    const uint64_t wait = number > kSlots ? number - kSlots : 0;
    VkSemaphoreWaitInfo w{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO}; w.semaphoreCount = 1; w.pSemaphores = &released; w.pValues = &wait;
    Check(vkWaitSemaphores(device, &w, 2'000'000'000ull), "a slot");
    Draw(t, fresh ? t : before); fresh = false;
    VkTimelineSemaphoreSubmitInfo times{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO}; times.signalSemaphoreValueCount = 1; times.pSignalSemaphoreValues = &number;
    VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO, &times}; s.commandBufferCount = 1; s.pCommandBuffers = &commands[slot]; s.signalSemaphoreCount = 1; s.pSignalSemaphores = &ready;
    Check(vkQueueSubmit(queue, 1, &s, VK_NULL_HANDLE), "submit");
    shared->submittedAt[slot] = Now(); shared->submitted.store(number); SetEvent(frame);
    return true;
  }
};
// What the screen shows where the window is, for a look afterwards. Only the client area of our own window.
bool Shot(HWND window, const std::wstring& path) {
  RECT r{}; POINT p{}; GetClientRect(window, &r); ClientToScreen(window, &p);
  const HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen); const HBITMAP bitmap = CreateCompatibleBitmap(screen, r.right, r.bottom); SelectObject(dc, bitmap);
  BitBlt(dc, 0, 0, r.right, r.bottom, screen, p.x, p.y, SRCCOPY);
  BITMAPINFOHEADER h{sizeof(h), r.right, -r.bottom, 1, 32, BI_RGB}; std::vector<uint32_t> pixels(size_t(r.right) * r.bottom);
  GetDIBits(dc, bitmap, 0, r.bottom, pixels.data(), reinterpret_cast<BITMAPINFO*>(&h), DIB_RGB_COLORS);
  BITMAPFILEHEADER f{0x4D42, DWORD(sizeof(f) + sizeof(h) + pixels.size() * 4), 0, 0, DWORD(sizeof(f) + sizeof(h))};
  FILE* file{}; _wfopen_s(&file, path.c_str(), L"wb"); if (!file) return false;
  fwrite(&f, sizeof(f), 1, file); fwrite(&h, sizeof(h), 1, file); fwrite(pixels.data(), 4, pixels.size(), file); fclose(file);
  DeleteObject(bitmap); DeleteDC(dc); ReleaseDC(nullptr, screen); return true;
}
}
int wmain(int argc, wchar_t** argv) {
  std::wstring exe, folder, log, shot; Mode mode = Mode::eDirect; double fps = 60, seconds = 10; bool generate = true, script = false; double killGame = 0, killHelper = 0; uint32_t w = 1280, h = 720;
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i]; const auto next = [&] { return i + 1 < argc ? argv[++i] : L""; };
    if (a == L"--helper") exe = next(); else if (a == L"--streamline") folder = next(); else if (a == L"--log") log = next(); else if (a == L"--shot") shot = next();
    else if (a == L"--fps") fps = _wtof(next()); else if (a == L"--seconds") seconds = _wtof(next()); else if (a == L"--generate") generate = _wtoi(next()) != 0;
    else if (a == L"--script") script = true; else if (a == L"--kill-game") killGame = _wtof(next()); else if (a == L"--kill-helper") killHelper = _wtof(next());
    else if (a == L"--size") swscanf_s(next(), L"%ux%u", &w, &h);
    else if (a == L"--mode") { const std::wstring m = next(); mode = m == L"child" ? Mode::eChild : m == L"overlay" ? Mode::eOverlay : Mode::eDirect; }
    else return 2;
  }
  _wfopen_s(&gLog, log.c_str(), L"w"); if (!gLog) return 2;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); timeBeginPeriod(1);
  static Game g; int code = 1;
  try {
    WNDCLASSW c{}; c.lpfnWndProc = Proc; c.hInstance = GetModuleHandleW(nullptr); c.hCursor = LoadCursorW(nullptr, IDC_ARROW); c.lpszClassName = L"mfgunlock-proto32-game"; RegisterClassW(&c);
    RECT r{0, 0, LONG(w), LONG(h)}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    g.window = CreateWindowExW(0, c.lpszClassName, L"MFG Unlock 32-bit prototype", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, 60, 60, r.right - r.left, r.bottom - r.top, nullptr, nullptr, c.hInstance, nullptr);
    ShowWindow(g.window, SW_SHOW); SetForegroundWindow(g.window);
    g.Start(exe, folder, log, mode, generate);
    const auto client = [&](uint32_t& cw, uint32_t& ch) { RECT q{}; GetClientRect(g.window, &q); cw = uint32_t(q.right); ch = uint32_t(q.bottom); };
    client(w, h); if (!g.Size(w, h)) Fail(g.shared->failed.load() ? g.shared->why : "the helper did not start");
    g.ready = g.Fence(g.shared->readyFence); g.released = g.Fence(g.shared->releasedFence);
    const int64_t start = Now(); double t = 0, next = 0, second = 0; uint64_t counted = 0; int step = 0; HWND other{}; bool shotDone = shot.empty();
    // Resizes, a minimise and a restore, and another window in front, one after the other; each for a second or two.
    const auto act = [&](double now) {
      if (!script || now < 2 + step * 1.5) return;
      const auto to = [&](int cw, int ch) { RECT q{0, 0, cw, ch}; AdjustWindowRect(&q, WS_OVERLAPPEDWINDOW, FALSE); SetWindowPos(g.window, nullptr, 0, 0, q.right - q.left, q.bottom - q.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); };
      switch (step++) {
      case 0: to(1600, 900); break; case 1: to(960, 540); break; case 2: to(1280, 720); break;
      case 3: ShowWindow(g.window, SW_MINIMIZE); break; case 4: ShowWindow(g.window, SW_RESTORE); break;
      case 5: other = CreateWindowExW(0, L"STATIC", L"another window", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 200, 200, 500, 300, nullptr, nullptr, nullptr, nullptr); SetForegroundWindow(other); break;
      case 6: DestroyWindow(other); SetForegroundWindow(g.window); break;
      case 7: SetWindowPos(g.window, nullptr, 160, 120, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); break;
      case 8: SetWindowLongW(g.window, GWL_STYLE, LONG(WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN)); SetWindowPos(g.window, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED); break;
      case 9: SetWindowLongW(g.window, GWL_STYLE, LONG(WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN)); to(1280, 720); SetWindowPos(g.window, nullptr, 60, 60, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED); break;
      default: --step; return;
      }
      Log("script step %d at %.1f s", step, now);
    };
    for (;;) {
      for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) { TranslateMessage(&m); DispatchMessageW(&m); }
      const double now = Seconds(Now() - start);
      if (gClosed || now >= seconds) break;
      if (killGame && now >= killGame) { Log("this process ends without a word"); fclose(gLog); TerminateProcess(GetCurrentProcess(), 9); }
      if (killHelper && now >= killHelper) { const HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, g.helperId); TerminateProcess(p, 9); CloseHandle(p); killHelper = 0; }
      act(now);
      if (!shotDone && now > seconds / 2) { SetWindowPos(g.window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); Sleep(30); shotDone = Shot(g.window, shot); SetWindowPos(g.window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); }
      uint32_t cw, ch; client(cw, ch);
      if (IsIconic(g.window) || !cw || !ch) { Sleep(10); continue; }
      if ((cw != g.width || ch != g.height) && !g.Size(cw, ch)) Fail("a new size");
      if (fps > 0) { while (Seconds(Now() - start) < next - 0.0015) Sleep(1); while (Seconds(Now() - start) < next) YieldProcessor(); next = (next < now - 0.1 ? now : next) + 1 / fps; }
      const double before = t; t = Seconds(Now() - start);
      if (!g.Frame(t, before)) { Log("the helper stopped answering (%s); the game goes on without it", g.shared->failed.load() ? g.shared->why : "process ended"); code = 5; break; }
      if (t - second >= 1) { MEMORYSTATUSEX m{sizeof(m)}; GlobalMemoryStatusEx(&m); Log("STAT fps=%.1f address space free=%.0f MB", double(g.number - counted) / (t - second), double(m.ullAvailVirtual) / 1048576); counted = g.number; second = t; }
    }
    if (code != 5) { g.shared->quit.store(1); SetEvent(g.frame);
      code = 0; for (int i = 0; WaitForSingleObject(g.helper, 0) == WAIT_TIMEOUT; ++i) { if (i > 100) { Log("the helper did not end"); TerminateProcess(g.helper, 9); code = 6; break; } g.Pumped(g.helper, 100); } }
    Log("END code=%d frames=%llu", code, g.number);
  } catch (const std::exception& e) { Log("FAILED %s; helper: %s", e.what(), g.shared ? g.shared->why : ""); if (g.helper) TerminateProcess(g.helper, 9); }
  fclose(gLog); TerminateProcess(GetCurrentProcess(), UINT(code));
}
