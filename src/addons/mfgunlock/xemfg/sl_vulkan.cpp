// SPDX-License-Identifier: MIT
#include "sl_vulkan.hpp"
#include "sl_vulkan_queues.hpp"
#include "vendor/xess_mod.h"
#include "../backend_selection.hpp"
#include "../force_fg.hpp"
#include "../sl_module.hpp"
#include "../streamline_location.hpp"
#include "../swapchain_format_guard.hpp"
#include <reshade.hpp>
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_helpers_vk.h>
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_params.h>
#include "../sl_host.hpp"
#include <DirectXMath.h>
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace mfgunlock::xemfg::native::vulkan {
bool VulkanLayerHost() noexcept;
}

namespace mfgunlock::xemfg::native::slvk {
namespace {
// The XeMFG log only runs with the XeMFG backend: the host's one-time events also go to ReShade.log
// (the periodic status does not).
void Log(const std::string& event, const std::string& fields, bool reshadeLog = true) {
  xess_mod::WriteLog(event.c_str(), fields);
  if (reshadeLog) reshade::log::message(reshade::log::level::info, ("mfgunlock: " + event + " " + fields).c_str());
}
std::string Quote(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) { if (c == '"' || c == '\\') out += '\\'; if (static_cast<unsigned char>(c) >= 0x20) out += c; }
  return out + "\"";
}

std::atomic<bool> active{};
// 1.13.1: the D3D12 host has Streamline; the Vulkan host takes it if the game creates a Vulkan device that presents.
std::atomic<bool> waitsForDevice{};
std::atomic<bool> takenFromD3D12{};
std::mutex reportLock;
std::string report = "not started";
void SetReport(const std::string& text) {
  { std::lock_guard guard(reportLock); report = text; }
  Log("sl_vulkan", "\"state\":" + Quote(text));
  // The log is buffered; a hang or crash right after a state change would lose it.
  using Flush = bool (*)(uint32_t);
  if (const auto flush = reinterpret_cast<Flush>(GetProcAddress(xess_mod::Self(), "MFGAXeLogFlush"))) flush(200);
}

HMODULE module{};
PFun_slInit* init{};
PFun_slSetVulkanInfo* setVulkanInfo{};
PFun_slGetFeatureRequirements* requirements{};
PFun_slGetNewFrameToken* newToken{};
PFun_slSetTagForFrame* setTags{};
PFun_slSetConstants* setConstants{};
PFun_slGetFeatureFunction* featureFunction{};
PFun_slIsFeatureLoaded* featureLoaded{};
PFun_slDLSSGSetOptions* dlssgOptions{};
PFun_slDLSSGGetState* dlssgState{};
PFun_slReflexSetOptions* reflexOptions{};
PFun_slReflexSleep* reflexSleep{};
PFun_slPCLSetMarker* marker{};
PFN_vkGetDeviceProcAddr slGdpa{};

// Streamline's proxies for the device it was given (sl_hooks.h, the mandatory Vulkan list).
VkDevice slDevice{};
VkInstance slInstance{};
// The game's surfaces and their windows (Streamline finds a swap chain's window through the surfaces it saw created).
std::mutex surfaceLock;
std::map<VkSurfaceKHR, HWND> surfaceWindows;
std::map<VkSurfaceKHR, bool> surfacesShown;
thread_local VkSurfaceKHR showing = VK_NULL_HANDLE;
PFN_vkCreateSwapchainKHR proxyCreateSwapchain{};
PFN_vkDestroySwapchainKHR proxyDestroySwapchain{};
PFN_vkGetSwapchainImagesKHR proxyGetSwapchainImages{};
PFN_vkAcquireNextImageKHR proxyAcquireNextImage{};
PFN_vkQueuePresentKHR proxyQueuePresent{};
PFN_vkDeviceWaitIdle proxyDeviceWaitIdle{};
std::atomic<bool> deviceReady{};
// 1.10.1 (plan item 7): Streamline steps aside for the session (swap chain format changed under it).
std::atomic<bool> bypassed{};
bool Routing() { return deviceReady.load() && !bypassed.load(); }
// 1.11.0 (plan item A3): the swap chain is FP16 (scRGB) HDR, which DLSS-G does not support
// (DLSS-G guide, section 11); the D3D12 host has the same notice (sl_host.hpp, KCD2's HDR).
std::atomic<bool> fp16Hdr{};
std::mutex queueLock;
std::map<VkQueue, VkDevice> queueDevice;  // filled lazily: Streamline's present proxy takes any queue of its device

// ------------------------------------------------------------- the callers
std::mutex callerLock;
std::map<HMODULE, bool> callerModules;
bool StreamlineModule(HMODULE m) {
  wchar_t path[MAX_PATH]{};
  if (!GetModuleFileNameW(m, path, MAX_PATH)) return false;
  std::wstring text = path;
  for (auto& c : text) c = static_cast<wchar_t>(towlower(c));
  const auto leaf = text.substr(text.find_last_of(L'\\') + 1);
  return text.find(L"\\mfgunlock-streamline\\") != std::wstring::npos || leaf.rfind(L"sl.", 0) == 0;
}
}  // namespace

bool IsStreamlineCaller(const void* address) noexcept {
  if (!module || !address) return false;
  HMODULE m{};
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(address), &m) || !m)
    return false;
  try {
    std::lock_guard guard(callerLock);
    const auto found = callerModules.find(m);
    if (found != callerModules.end()) return found->second;
    const bool sl = StreamlineModule(m);
    callerModules[m] = sl;
    return sl;
  } catch (...) { return false; }
}

bool Wanted() noexcept {
  static const bool wanted = [] {
    if (backend::Read() != backend::Kind::DlssG || !vulkan::VulkanLayerHost()) return false;
    const auto ini = backend::Directory() / L"MFGAdaUnlock.ini";
    const bool add = GetPrivateProfileIntW(L"DLSSG", L"AddFrameGeneration", 0, ini.c_str()) != 0 ||
                     GetPrivateProfileIntW(L"DLSSG", L"HostStreamline", 0, ini.c_str()) != 0;
    // [DLSSG] HostVulkan=0 keeps the Vulkan route off while the D3D12 one stays on.
    return add && GetPrivateProfileIntW(L"DLSSG", L"HostVulkan", 1, ini.c_str()) != 0;
  }();
  return wanted;
}
bool Active() noexcept { return active.load(std::memory_order_acquire); }

namespace {
std::string Utf8(const std::wstring& text) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string out(n > 0 ? n : 0, '\0');
  if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
  return out;
}

// 1.13.1: a sl.interposer.dll mapped in the process that is not MFG Unlock's (its host's module or its folder).
bool ForeignInterposerLoaded() {
  HMODULE modules[1024]{};
  DWORD bytes = 0;
  if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return false;
  const DWORD count = (std::min)(static_cast<DWORD>(bytes / sizeof(HMODULE)), static_cast<DWORD>(std::size(modules)));
  for (DWORD i = 0; i < count; ++i) {
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(modules[i], path, MAX_PATH)) continue;
    const wchar_t* leaf = wcsrchr(path, L'\\');
    leaf = leaf ? leaf + 1 : path;
    if (_wcsicmp(leaf, L"sl.interposer.dll") != 0) continue;
    if (modules[i] == module || sllocation::InOurFolder(path)) continue;
    std::wstring lower = path;
    for (auto& c : lower) c = static_cast<wchar_t>(towlower(c));
    if (lower.find(L"\\mfgunlock-streamline\\") != std::wstring::npos) continue;
    return true;
  }
  return false;
}

// `atDevice`: called when the game creates its Vulkan device, Streamline handed over from the D3D12 host.
void Begin(bool atDevice) {
  [atDevice] {
    try {
      if (!Wanted()) return;
      const bool ours = slmodule::StartedByUs();
      // 1.10.1 (plan item 1): only a started Streamline (sl.common.dll mapped) is the game's.
      if (!ours && slmodule::StartedByAnother()) { SetReport("the game has its own Streamline; not hosting"); return; }
      // 1.13.1: at the game's vkCreateDevice a game's own Vulkan Streamline is already mapped (its interposer
      // makes the instance and the device), so what is loaded decides and the disk is not looked at: a stray
      // sl.interposer.dll left in Red Dead Redemption 2's folder (the game has no Streamline) stopped hosting.
      if (atDevice && ForeignInterposerLoaded()) { SetReport("the game has its own Streamline loaded; not hosting"); return; }
      // ReShade's layer loads before a Vulkan game maps its own Streamline (DOOM: The Dark Ages ships it in
      // streamline\production\): a game that ships sl.interposer.dll is never hosted. 1.13.1: only with
      // sl.common.dll beside it, as a Streamline that can start has; a lone interposer is a leftover.
      if (!atDevice) {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const auto gameDir = std::filesystem::path(exe).parent_path();
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(gameDir, std::filesystem::directory_options::skip_permission_denied, ec);
             it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
          if (ec) break;
          if (it.depth() > 2) { it.disable_recursion_pending(); continue; }
          const auto& path = it->path();
          if (it->is_directory(ec) && (_wcsicmp(path.filename().c_str(), L"MFGUnlock-Streamline") == 0 ||
                                       _wcsicmp(path.c_str(), sllocation::Ours().folder.c_str()) == 0)) { it.disable_recursion_pending(); continue; }
          if (sllocation::InOurFolder(path.wstring())) continue;  // 1.12.2: a StreamlineFolder inside the game's
          if (_wcsicmp(path.filename().c_str(), L"sl.interposer.dll") == 0) {
            if (!std::filesystem::is_regular_file(path.parent_path() / L"sl.common.dll", ec)) {
              Log("sl_vulkan_ignored", "\"file\":" + Quote(Utf8(path.wstring())) + ",\"reason\":\"no sl.common.dll beside it\"");
              continue;
            }
            SetReport("the game ships its own Streamline (" + Utf8(path.wstring()) + "); not hosting");
            return;
          }
        }
      }
      // 1.12.2 (item 5): [DLSSG] StreamlineFolder, the exe's, the addon's or a launcher's folder (sllocation).
      const auto& where = sllocation::Ours();
      const auto folder = where.folder;
      if (!where.found) {
        SetReport(where.override_incomplete
                      ? "StreamlineFolder has no sl.interposer.dll and sl.dlss_g.dll, nor has MFGUnlock-Streamline beside the game or the addon"
                      : "MFGUnlock-Streamline\\sl.interposer.dll or sl.dlss_g.dll is missing beside the game and the addon");
        return;
      }
      if (ours)
        if (!(takenFromD3D12 = slhost::HandOverToVulkan())) {
          SetReport("MFG Unlock's Streamline is in use for D3D12; not hosting");
          return;
        }
      module = LoadLibraryExW((folder / L"sl.interposer.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      if (!module) { SetReport("sl.interposer.dll did not load (" + std::to_string(GetLastError()) + ")"); return; }
      slmodule::HostLoaded(module);
      const auto get = [](const char* name) { return GetProcAddress(module, name); };
      init = reinterpret_cast<PFun_slInit*>(get("slInit"));
      setVulkanInfo = reinterpret_cast<PFun_slSetVulkanInfo*>(get("slSetVulkanInfo"));
      requirements = reinterpret_cast<PFun_slGetFeatureRequirements*>(get("slGetFeatureRequirements"));
      newToken = reinterpret_cast<PFun_slGetNewFrameToken*>(get("slGetNewFrameToken"));
      setTags = reinterpret_cast<PFun_slSetTagForFrame*>(get("slSetTagForFrame"));
      setConstants = reinterpret_cast<PFun_slSetConstants*>(get("slSetConstants"));
      featureFunction = reinterpret_cast<PFun_slGetFeatureFunction*>(get("slGetFeatureFunction"));
      featureLoaded = reinterpret_cast<PFun_slIsFeatureLoaded*>(get("slIsFeatureLoaded"));
      slGdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(get("vkGetDeviceProcAddr"));
      if (!init || !setVulkanInfo || !requirements || !newToken || !setTags || !setConstants || !featureFunction || !slGdpa) {
        SetReport("sl.interposer.dll lacks the Streamline 2 Vulkan entry points");
        return;
      }
      const std::wstring folderText = folder.wstring(), logs = backend::Directory().wstring();
      const wchar_t* paths[] = {folderText.c_str()};
      const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
      sl::Preferences p{};
      p.pathsToPlugins = paths;
      p.numPathsToPlugins = 1;
      p.pathToLogsAndData = logs.c_str();
      p.featuresToLoad = features;
      p.numFeaturesToLoad = 3;
      p.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
      p.engine = sl::EngineType::eCustom;
      p.engineVersion = "1.10.0";
      p.projectId = forcefg::kHostProjectId;
      p.renderAPI = sl::RenderAPI::eVulkan;
      const sl::Result result = init(p, sl::kSDKVersion);
      if (result != sl::Result::eOk) { SetReport("slInit (Vulkan) failed (" + std::to_string(int(result)) + ")"); return; }
      active = true;
      SetReport("Streamline 2 started for Vulkan; waiting for the game's device");
    } catch (...) { SetReport("exception while starting Streamline"); }
  }();
}
}  // namespace

bool Start() noexcept {
  // Once, and never waiting: slInit's DLSS-G plugin creates its own Vulkan instance to probe the driver, ReShade's
  // layer runs the addon's create_device again inside it, and a std::call_once here deadlocked RDR2 at startup.
  static std::atomic<bool> started{false};
  if (started.exchange(true)) return Active();
  // That instance also comes from the D3D12 host's slInit. Streamline stays with D3D12 until the game creates a
  // Vulkan device that presents: an instance alone is also what a D3D12 game makes to look at the GPU.
  if (slmodule::StartedByUs()) {
    waitsForDevice = true;
    try { SetReport("MFG Unlock's Streamline started for a D3D12 device; it moves here if the game creates a Vulkan device"); } catch (...) {}
  } else {
    Begin(false);
  }
  return Active();
}

bool BeforeDevice(const VkDeviceCreateInfo* info) noexcept {
  bool presents = false;
  for (uint32_t i = 0; info && i < info->enabledExtensionCount; ++i)
    presents = presents || !strcmp(info->ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  if (!presents) return false;
  // Any other state of the D3D12 host (inside its slInit, failed, or in use by a D3D12 swap chain) stays as it is.
  if (slhost::Current() == slhost::State::kReady && waitsForDevice.exchange(false)) Begin(true);
  return Active();
}

// ------------------------------------------------------------- the device
struct DeviceEdit {
  VkDeviceCreateInfo info{};
  std::vector<const char*> extensions;
  std::vector<VkDeviceQueueCreateInfo> queues;
  std::vector<std::vector<float>> priorities;
  VkPhysicalDeviceVulkan12Features own12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceVulkan13Features own13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  // The game's own 1.2/1.3 feature structures, raised in place for the call and restored after it.
  VkPhysicalDeviceVulkan12Features* game12{};
  VkPhysicalDeviceVulkan13Features* game13{};
  VkPhysicalDeviceVulkan12Features saved12{};
  VkPhysicalDeviceVulkan13Features saved13{};
  uint32_t computeFamily{}, computeIndex{}, graphicsFamily{}, graphicsIndex{};
};
void DeviceEditDeleter::operator()(DeviceEdit* edit) const noexcept { delete edit; }

namespace {
// ORs the VkBool32 members of a Vulkan 1.x features structure (everything after sType and pNext).
template <class T> void Raise(T& target, const T& wanted) {
  constexpr size_t offset = offsetof(T, pNext) + sizeof(void*);
  auto* t = reinterpret_cast<VkBool32*>(reinterpret_cast<char*>(&target) + offset);
  const auto* w = reinterpret_cast<const VkBool32*>(reinterpret_cast<const char*>(&wanted) + offset);
  for (size_t i = 0; i < (sizeof(T) - offset) / sizeof(VkBool32); ++i) t[i] = t[i] || w[i];
}
template <class T> bool Any(const T& value) {
  constexpr size_t offset = offsetof(T, pNext) + sizeof(void*);
  const auto* v = reinterpret_cast<const VkBool32*>(reinterpret_cast<const char*>(&value) + offset);
  for (size_t i = 0; i < (sizeof(T) - offset) / sizeof(VkBool32); ++i) if (v[i]) return true;
  return false;
}
}  // namespace

DeviceEditPtr EditDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info) noexcept {
  if (!Active() || !info || !physical) return {};
  try {
    const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    const auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        GetProcAddress(loader, "vkGetPhysicalDeviceQueueFamilyProperties"));
    const auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        GetProcAddress(loader, "vkEnumerateDeviceExtensionProperties"));
    if (!families || !enumerate) { SetReport("vulkan-1 lacks the queue or extension queries"); return {}; }
    DeviceEditPtr edit(new DeviceEdit);
    edit->info = *info;
    edit->extensions.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
    uint32_t available = 0;
    enumerate(physical, nullptr, &available, nullptr);
    std::vector<VkExtensionProperties> supported(available);
    enumerate(physical, nullptr, &available, supported.data());
    const auto isSupported = [&](const char* name) {
      return std::any_of(supported.begin(), supported.end(), [&](const auto& e) { return !strcmp(e.extensionName, name); });
    };
    uint32_t extraCompute = 0, extraGraphics = 0;
    VkPhysicalDeviceVulkan12Features want12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    std::string added, skipped;
    for (const sl::Feature feature : {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL}) {
      sl::FeatureRequirements r{};
      if (requirements(feature, r) != sl::Result::eOk) continue;
      extraCompute = (std::max)(extraCompute, r.vkNumComputeQueuesRequired);
      extraGraphics = (std::max)(extraGraphics, r.vkNumGraphicsQueuesRequired);
      for (uint32_t i = 0; i < r.vkNumDeviceExtensions; ++i) {
        const char* name = r.vkDeviceExtensions[i];
        if (std::any_of(edit->extensions.begin(), edit->extensions.end(), [&](const char* e) { return !strcmp(e, name); })) continue;
        if (!isSupported(name)) { skipped += std::string(skipped.empty() ? "" : ",") + name; continue; }
        edit->extensions.push_back(name);
        added += std::string(added.empty() ? "" : ",") + name;
      }
      Raise(want12, sl::getVkPhysicalDeviceVulkan12Features(r.vkNumFeatures12, r.vkFeatures12));
      Raise(want13, sl::getVkPhysicalDeviceVulkan13Features(r.vkNumFeatures13, r.vkFeatures13));
    }
    // 1.13.1: Streamline's plugins work out NGX's Vulkan requirements while they load, for the API of that slInit:
    // after the D3D12 host's they lack these, which the same files ask for when loaded for Vulkan.
    if (takenFromD3D12.load()) {
      for (const char* name : {VK_NV_OPTICAL_FLOW_EXTENSION_NAME, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME}) {
        if (std::any_of(edit->extensions.begin(), edit->extensions.end(), [&](const char* e) { return !strcmp(e, name); })) continue;
        if (!isSupported(name)) { skipped += std::string(skipped.empty() ? "" : ",") + name; continue; }
        edit->extensions.push_back(name);
        added += std::string(added.empty() ? "" : ",") + name;
      }
      want12.bufferDeviceAddress = VK_TRUE;
      want13.synchronization2 = VK_TRUE;
    }
    // Features: raised in the game's own structures when it has them, else added at the head of its chain.
    for (auto* node = static_cast<const VkBaseInStructure*>(info->pNext); node; node = node->pNext) {
      if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
        edit->game12 = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(const_cast<VkBaseInStructure*>(node));
      if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
        edit->game13 = reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(const_cast<VkBaseInStructure*>(node));
    }
    const void* head = info->pNext;
    if (Any(want12)) {
      if (edit->game12) { edit->saved12 = *edit->game12; Raise(*edit->game12, want12); }
      else { edit->own12 = want12; edit->own12.pNext = const_cast<void*>(head); head = &edit->own12; }
    }
    if (Any(want13)) {
      if (edit->game13) { edit->saved13 = *edit->game13; Raise(*edit->game13, want13); }
      else { edit->own13 = want13; edit->own13.pNext = const_cast<void*>(head); head = &edit->own13; }
    }
    edit->info.pNext = head;
    // Queues: Streamline's come after the game's in the same family (sl_vulkan_queues.hpp).
    uint32_t count = 0;
    families(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> props(count);
    families(physical, &count, props.data());
    static_assert(queues::kGraphics == VK_QUEUE_GRAPHICS_BIT && queues::kCompute == VK_QUEUE_COMPUTE_BIT);
    std::vector<queues::Family> familyList;
    for (const auto& f : props) familyList.push_back({static_cast<uint32_t>(f.queueFlags), f.queueCount});
    std::vector<queues::Entry> gameEntries;
    for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i) {
      const auto& q = info->pQueueCreateInfos[i];
      gameEntries.push_back({q.queueFamilyIndex, q.queueCount, q.flags != 0, static_cast<int>(i)});
    }
    const queues::Plan plan = queues::PlanQueues(familyList, gameEntries, extraCompute, extraGraphics);
    if (!plan.ok) { SetReport("no graphics queue family"); return {}; }
    // The game's queues, for the log (RDR2 asks for every queue of a family).
    std::string gameQueues;
    for (const auto& e : gameEntries)
      gameQueues += std::string(gameQueues.empty() ? "" : ",") + std::to_string(e.family) + ":" +
                    std::to_string(e.count) + "/" + std::to_string(props[e.family].queueCount);
    edit->priorities.reserve(plan.entries.size());
    for (const auto& e : plan.entries) {
      if (e.source >= 0) {
        VkDeviceQueueCreateInfo q = info->pQueueCreateInfos[e.source];
        if (e.count != q.queueCount) {
          auto& p = edit->priorities.emplace_back(q.pQueuePriorities, q.pQueuePriorities + q.queueCount);
          p.resize(e.count, 1.0f);
          q.queueCount = e.count;
          q.pQueuePriorities = p.data();
        }
        edit->queues.push_back(q);
      } else {
        auto& p = edit->priorities.emplace_back(e.count, 1.0f);
        VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q.queueFamilyIndex = e.family;
        q.queueCount = e.count;
        q.pQueuePriorities = p.data();
        edit->queues.push_back(q);
      }
    }
    edit->computeFamily = plan.compute.family;
    edit->computeIndex = plan.compute.index;
    edit->graphicsFamily = plan.graphics.family;
    edit->graphicsIndex = plan.graphics.index;
    std::string shared;
    if (plan.compute.shared) shared = "compute";
    if (plan.graphics.shared) shared += std::string(shared.empty() ? "" : ",") + "graphics";
    uint32_t compute = edit->computeFamily, graphics = edit->graphicsFamily;
    edit->info.queueCreateInfoCount = static_cast<uint32_t>(edit->queues.size());
    edit->info.pQueueCreateInfos = edit->queues.data();
    edit->info.enabledExtensionCount = static_cast<uint32_t>(edit->extensions.size());
    edit->info.ppEnabledExtensionNames = edit->extensions.data();
    Log("sl_vulkan_device", "\"added_extensions\":" + Quote(added) + ",\"unsupported\":" + Quote(skipped) +
        ",\"compute\":[" + std::to_string(compute) + "," + std::to_string(extraCompute) + "],\"graphics\":[" +
        std::to_string(graphics) + "," + std::to_string(extraGraphics) + "],\"indices\":[" + std::to_string(edit->computeIndex) +
        "," + std::to_string(edit->graphicsIndex) + "],\"game_queues\":" + Quote(gameQueues) + ",\"shared\":" + Quote(shared) +
        ",\"features12\":" + (Any(want12) ? "true" : "false") +
        ",\"features13\":" + (Any(want13) ? "true" : "false"));
    return edit;
  } catch (...) { SetReport("exception while editing the device"); return {}; }
}
const VkDeviceCreateInfo* Edited(DeviceEdit* edit, const VkDeviceCreateInfo* fallback) noexcept {
  return edit ? &edit->info : fallback;
}
void Restore(DeviceEdit* edit) noexcept {
  if (!edit) return;
  if (edit->game12) { const void* next = edit->game12->pNext; *edit->game12 = edit->saved12; edit->game12->pNext = const_cast<void*>(next); edit->game12 = nullptr; }
  if (edit->game13) { const void* next = edit->game13->pNext; *edit->game13 = edit->saved13; edit->game13->pNext = const_cast<void*>(next); edit->game13 = nullptr; }
}

void DeviceCreated(DeviceEdit* edit, VkInstance instance, VkPhysicalDevice physical, VkDevice device) noexcept {
  if (!edit || !Active() || deviceReady.load()) return;
  try {
    sl::VulkanInfo info{};
    info.device = device;
    info.instance = instance;
    info.physicalDevice = physical;
    info.computeQueueIndex = edit->computeIndex;
    info.computeQueueFamily = edit->computeFamily;
    info.graphicsQueueIndex = edit->graphicsIndex;
    info.graphicsQueueFamily = edit->graphicsFamily;
    const sl::Result result = setVulkanInfo(info);
    if (result != sl::Result::eOk) { SetReport("slSetVulkanInfo failed (" + std::to_string(int(result)) + ")"); return; }
    slDevice = device;
    slInstance = instance;
    const auto proxy = [&](const char* name) { return slGdpa(device, name); };
    proxyCreateSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(proxy("vkCreateSwapchainKHR"));
    proxyDestroySwapchain = reinterpret_cast<PFN_vkDestroySwapchainKHR>(proxy("vkDestroySwapchainKHR"));
    proxyGetSwapchainImages = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(proxy("vkGetSwapchainImagesKHR"));
    proxyAcquireNextImage = reinterpret_cast<PFN_vkAcquireNextImageKHR>(proxy("vkAcquireNextImageKHR"));
    proxyQueuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(proxy("vkQueuePresentKHR"));
    proxyDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(proxy("vkDeviceWaitIdle"));
    if (!proxyCreateSwapchain || !proxyQueuePresent || !proxyAcquireNextImage || !proxyGetSwapchainImages) {
      SetReport("sl.interposer gave no swap chain proxies");
      return;
    }
    bool loaded = false;
    if (featureLoaded) featureLoaded(sl::kFeatureDLSS_G, loaded);
    void* fn = nullptr;
    if (featureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", fn) == sl::Result::eOk) dlssgOptions = reinterpret_cast<PFun_slDLSSGSetOptions*>(fn);
    fn = nullptr;
    if (featureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", fn) == sl::Result::eOk) dlssgState = reinterpret_cast<PFun_slDLSSGGetState*>(fn);
    fn = nullptr;
    if (featureFunction(sl::kFeatureReflex, "slReflexSetOptions", fn) == sl::Result::eOk) reflexOptions = reinterpret_cast<PFun_slReflexSetOptions*>(fn);
    fn = nullptr;
    if (featureFunction(sl::kFeatureReflex, "slReflexSleep", fn) == sl::Result::eOk) reflexSleep = reinterpret_cast<PFun_slReflexSleep*>(fn);
    fn = nullptr;
    if (featureFunction(sl::kFeaturePCL, "slPCLSetMarker", fn) == sl::Result::eOk) marker = reinterpret_cast<PFun_slPCLSetMarker*>(fn);
    if (!loaded || !dlssgOptions) { SetReport("Streamline started, but DLSS-G did not load on this GPU or driver"); return; }
    if (reflexOptions) {
      sl::ReflexOptions reflex{};
      reflex.mode = sl::ReflexMode::eLowLatency;
      reflexOptions(reflex);
    }
    deviceReady = true;
    SetReport("the game's Vulkan device is Streamline's; waiting for its swap chain");
  } catch (...) { SetReport("exception at slSetVulkanInfo"); }
}

// Streamline must go before the device does: without slShutdown, sl.dlss_g cleaned up when the process ended, with
// the destroyed device (access violation in nvoglv64 or sl.dlss_g at the game's exit). Its plugins stay mapped: the
// addon keeps sl.dlss_g.dll for the process (module_session.hpp), and slShutdown alone would unmap the sl.common.dll
// it still calls at exit. DLSS-G is turned off and its resources freed first: slShutdown with it on crashed in the driver.
void DeviceDestroying(VkDevice device) noexcept {
  if (!device || device != slDevice || !active.exchange(false)) return;
  deviceReady = false;  // the game's calls go to the driver again; a later device of the game is not hosted
  sl::DLSSGOptions off{};
  off.mode = sl::DLSSGMode::eOff;
  if (dlssgOptions) dlssgOptions(sl::ViewportHandle{0}, off);
  if (const auto freeResources = reinterpret_cast<PFun_slFreeResources*>(GetProcAddress(module, "slFreeResources")))
    freeResources(sl::kFeatureDLSS_G, sl::ViewportHandle{0});
  HMODULE modules[1024];
  DWORD bytes = 0;
  if (EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes))
    for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < std::size(modules); ++i) {
      HMODULE kept{};  // the reference is kept; by its export, since downloaded plugins have other file names
      if (GetProcAddress(modules[i], "slGetPluginFunction"))
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(modules[i]), &kept);
    }
  const auto shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(module, "slShutdown"));
  const sl::Result result = shutdown ? shutdown() : sl::Result::eErrorMissingOrInvalidAPI;
  try {
    SetReport(result == sl::Result::eOk ? "the game destroyed its Vulkan device; Streamline shut down"
                                        : "slShutdown (Vulkan) failed (" + std::to_string(int(result)) + ")");
  } catch (...) {}
}

// ------------------------------------------------------------- frames (as sl_host.hpp)
namespace {
std::mutex framesLock;
uint32_t nextIndex = 1, pending[8]{}, pendingCount = 0, presenting = 0, slept = 0;
std::atomic<uint64_t> evaluations{}, tagged{}, presents{};
std::atomic<bool> optionsOn{}, swapchainSeen{};
sl::FrameToken* TokenFor(uint32_t index) {
  sl::FrameToken* t = nullptr;
  if (!newToken || newToken(t, &index) != sl::Result::eOk) return nullptr;
  return t;
}
void Mark(sl::PCLMarker which, uint32_t index) {
  if (!marker || !index) return;
  if (sl::FrameToken* t = TokenFor(index)) marker(which, *t);
}
uint32_t BeginFrame() {
  uint32_t index;
  bool markStart;
  {
    std::lock_guard guard(framesLock);
    index = nextIndex++;
    if (pendingCount == std::size(pending)) { for (uint32_t i = 1; i < pendingCount; ++i) pending[i - 1] = pending[i]; --pendingCount; }
    pending[pendingCount++] = index;
    markStart = index != slept;
  }
  if (markStart) Mark(sl::PCLMarker::eSimulationStart, index);
  Mark(sl::PCLMarker::eSimulationEnd, index);
  Mark(sl::PCLMarker::eRenderSubmitStart, index);
  return index;
}
uint32_t PresentFrame() {
  std::lock_guard guard(framesLock);
  if (pendingCount == 0) return presenting = 0;
  while (pendingCount > 2) { for (uint32_t i = 1; i < pendingCount; ++i) pending[i - 1] = pending[i]; --pendingCount; }
  presenting = pending[0];
  for (uint32_t i = 1; i < pendingCount; ++i) pending[i - 1] = pending[i];
  --pendingCount;
  return presenting;
}
std::mutex featuresLock;
std::map<const NVSDK_NGX_Handle*, int> createFlags;
}  // namespace

// ------------------------------------------------------------- proxies
void SurfaceCreated(VkSurfaceKHR surface, HWND window) noexcept {
  try { std::lock_guard guard(surfaceLock); surfaceWindows[surface] = window; surfacesShown.erase(surface); } catch (...) {}
}
void SurfaceDestroyed(VkSurfaceKHR surface) noexcept {
  try { std::lock_guard guard(surfaceLock); surfaceWindows.erase(surface); surfacesShown.erase(surface); } catch (...) {}
}
VkSurfaceKHR ShowingSurface() noexcept { return showing; }
// The game's surface predates Streamline's setup: Streamline's vkCreateWin32SurfaceKHR is called with its window,
// and native_vulkan.cpp's hook answers with the existing surface instead of creating one.
void ShowSurface(VkSurfaceKHR surface) noexcept {
  HWND window{};
  {
    std::lock_guard guard(surfaceLock);
    if (surfacesShown[surface]) return;
    surfacesShown[surface] = true;
    if (const auto it = surfaceWindows.find(surface); it != surfaceWindows.end()) window = it->second;
  }
  const auto create = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(GetProcAddress(module, "vkCreateWin32SurfaceKHR"));
  if (!create || !window || !slInstance) {
    Log("sl_vulkan_surface", std::string("\"shown\":false,\"proxy\":") + (create ? "true" : "false") + ",\"window\":" +
        (window ? "true" : "false"));
    return;
  }
  VkWin32SurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
  ci.hinstance = GetModuleHandleW(nullptr);
  ci.hwnd = window;
  VkSurfaceKHR shown = VK_NULL_HANDLE;
  showing = surface;
  const VkResult r = create(slInstance, &ci, nullptr, &shown);
  showing = VK_NULL_HANDLE;
  Log("sl_vulkan_surface", "\"result\":" + std::to_string(int(r)) + ",\"same\":" + (shown == surface ? "true" : "false"));
  if (r == VK_SUCCESS && shown != surface && shown != VK_NULL_HANDLE) {
    // Streamline did not go through the hooks: it made its own surface, which is not the swap chain's.
    if (const auto destroy = reinterpret_cast<PFN_vkDestroySurfaceKHR>(GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkDestroySurfaceKHR")))
      destroy(slInstance, shown, nullptr);
  }
}
bool CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator,
                     VkSwapchainKHR* output, VkResult& result) noexcept {
  if (!Routing() || device != slDevice) return false;
  if (info) ShowSurface(info->surface);
  const scguard::Watch watch;
  result = proxyCreateSwapchain(device, info, allocator, output);
  // 1.10.1 (plan item 7): another addon (RenoDX's HDR upgrade) changed the real swap chain's
  // format under Streamline, whose buffers keep the game's: the game would draw in one format
  // and present in another (RDR2 crashed). Streamline steps aside; the game runs without it.
  if (result == VK_SUCCESS && watch.Changed()) {
    if (proxyDestroySwapchain) proxyDestroySwapchain(device, *output, allocator);
    *output = VK_NULL_HANDLE;
    bypassed = true;
    SetReport("not used: another addon changed the swap chain's format under Streamline (" + watch.Text() +
              "; RenoDX's HDR upgrade?). Use the game's own HDR, or turn the other addon's swap chain upgrade off");
    return false;
  }
  if (result == VK_SUCCESS && !swapchainSeen.exchange(true))
    SetReport("the game's swap chain is Streamline's (" + std::to_string(info ? info->imageExtent.width : 0) + "x" +
              std::to_string(info ? info->imageExtent.height : 0) + ")");
  // After the line above, so the support report keeps the notice.
  if (result == VK_SUCCESS && info) {
    const bool fp16 = info->imageFormat == VK_FORMAT_R16G16B16A16_SFLOAT;
    if (fp16 != fp16Hdr.exchange(fp16))
      SetReport(fp16 ? "the game's HDR uses an FP16 (scRGB) swap chain, which DLSS-G does not support: no frames are "
                       "generated. Turn the game's HDR off, or use the XeMFG method"
                     : "the game's swap chain left FP16 HDR; DLSS-G can generate again");
  }
  return true;
}
bool DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator) noexcept {
  if (!Routing() || device != slDevice || !proxyDestroySwapchain) return false;
  proxyDestroySwapchain(device, swapchain, allocator);
  return true;
}
bool GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images, VkResult& result) noexcept {
  if (!Routing() || device != slDevice) return false;
  result = proxyGetSwapchainImages(device, swapchain, count, images);
  return true;
}
bool AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                      uint32_t* index, VkResult& result) noexcept {
  if (!Routing() || device != slDevice) return false;
  result = proxyAcquireNextImage(device, swapchain, timeout, semaphore, fence, index);
  return true;
}
bool DeviceWaitIdle(VkDevice device, VkResult& result) noexcept {
  if (!Routing() || device != slDevice || !proxyDeviceWaitIdle) return false;
  result = proxyDeviceWaitIdle(device);
  return true;
}
bool QueuePresent(VkQueue queue, const VkPresentInfoKHR* info, VkResult& result) noexcept {
  if (!Routing() || !swapchainSeen.load()) return false;
  const uint32_t index = PresentFrame();
  if (index) {
    Mark(sl::PCLMarker::eRenderSubmitEnd, index);
    Mark(sl::PCLMarker::ePresentStart, index);
    presents.fetch_add(1, std::memory_order_relaxed);
    // Every game frame, as on D3D12: the panel's multiplier replaces the count in the addon's wrapper.
    if (optionsOn.load() || tagged.load() > 2) {
      sl::DLSSGOptions options{};
      options.mode = sl::DLSSGMode::eOn;
      options.numFramesToGenerate = 1;
      const sl::Result r = dlssgOptions(sl::ViewportHandle{0}, options);
      if (!optionsOn.exchange(true))
        SetReport(r == sl::Result::eOk ? "DLSS-G turned on from the game's DLSS Super Resolution (Vulkan)"
                                       : "slDLSSGSetOptions failed (" + std::to_string(int(r)) + ")");
    }
    static uint64_t lastTick = 0;
    if (dlssgState && GetTickCount64() - lastTick >= 2000) {
      lastTick = GetTickCount64();
      sl::DLSSGState st{};
      if (dlssgState(sl::ViewportHandle{0}, st, nullptr) == sl::Result::eOk)
        Log("sl_vulkan_status", "\"status\":" + std::to_string(unsigned(st.status)) + ",\"presented_per_frame\":" +
            std::to_string(st.numFramesActuallyPresented) + ",\"presents\":" + std::to_string(presents.load()) +
            ",\"evaluations\":" + std::to_string(evaluations.load()), false);
    }
  }
  result = proxyQueuePresent(queue, info);
  if (index) {
    Mark(sl::PCLMarker::ePresentEnd, index);
    uint32_t next;
    { std::lock_guard guard(framesLock); next = nextIndex; }
    if (reflexSleep) {
      if (sl::FrameToken* t = TokenFor(next)) {
        reflexSleep(*t);
        Mark(sl::PCLMarker::eSimulationStart, next);
        std::lock_guard guard(framesLock);
        slept = next;
      }
    }
  }
  return true;
}

// ------------------------------------------------------------- DLSS SR
void FeatureCreated(const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params) noexcept {
  if (!Active() || !handle || !params) return;
  int flags = 0;
  params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags);
  std::lock_guard guard(featuresLock);
  createFlags[handle] = flags;
}

void AfterEvaluate(VkCommandBuffer command, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* p,
                   uint32_t depthUsage, uint32_t motionUsage) noexcept {
  if (!Routing() || !swapchainSeen.load() || !command || !p) return;
  try {
    int flags = -1;
    {
      std::lock_guard guard(featuresLock);
      if (const auto found = createFlags.find(handle); found != createFlags.end()) flags = found->second;
    }
    void* depthValue{}; void* motionValue{}; void* outputValue{};
    p->Get(NVSDK_NGX_Parameter_Depth, &depthValue);
    p->Get(NVSDK_NGX_Parameter_MotionVectors, &motionValue);
    p->Get(NVSDK_NGX_Parameter_Output, &outputValue);
    const auto* depth = static_cast<const NVSDK_NGX_Resource_VK*>(depthValue);
    const auto* motion = static_cast<const NVSDK_NGX_Resource_VK*>(motionValue);
    const auto* output = static_cast<const NVSDK_NGX_Resource_VK*>(outputValue);
    if (!depth || !motion || !output || depth->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW ||
        motion->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || output->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW)
      return;
    const auto& d = depth->Resource.ImageViewInfo;
    const auto& m = motion->Resource.ImageViewInfo;
    const auto& o = output->Resource.ImageViewInfo;
    if (flags < 0) flags = m.Width < o.Width ? NVSDK_NGX_DLSS_Feature_Flags_MVLowRes : 0;
    const auto getUint = [&](const char* name, unsigned fallback) { unsigned v = fallback; p->Get(name, &v); return v; };
    const auto getFloat = [&](const char* name, float fallback) { float v = fallback; p->Get(name, &v); return v; };
    const uint32_t frame = BeginFrame();
    sl::FrameToken* current = TokenFor(frame);
    if (!current) return;
    evaluations.fetch_add(1, std::memory_order_relaxed);
    unsigned width = getUint(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0);
    unsigned height = getUint(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0);
    if (!width || !height) { width = d.Width; height = d.Height; }
    const bool lowRes = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
    const bool inverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
    const bool jittered = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) != 0;
    sl::Extent depthExtent{getUint(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0),
                           getUint(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0), width, height};
    sl::Extent motionExtent{getUint(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0),
                            getUint(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0), lowRes ? width : o.Width,
                            lowRes ? height : o.Height};
    // NGX Vulkan reads its inputs as sampled images; they stay in that layout after the evaluation.
    const auto describe = [](const NVSDK_NGX_ImageViewInfo_VK& v, uint32_t usage) {
      sl::Resource r(sl::ResourceType::eTex2d, v.Image, nullptr, v.ImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      r.width = v.Width;
      r.height = v.Height;
      r.nativeFormat = static_cast<uint32_t>(v.Format);
      r.mipLevels = v.SubresourceRange.levelCount;
      r.arrayLayers = v.SubresourceRange.layerCount;
      r.usage = usage;
      return r;
    };
    sl::Resource depthResource = describe(d, depthUsage);
    sl::Resource motionResource = describe(m, motionUsage);
    const sl::ResourceTag tags[] = {
        sl::ResourceTag(&depthResource, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &depthExtent),
        sl::ResourceTag(&motionResource, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &motionExtent)};
    const sl::Result tagResult = setTags(*current, sl::ViewportHandle{0}, tags, 2, reinterpret_cast<sl::CommandBuffer*>(command));
    static std::atomic<int> logged{};
    if (logged.fetch_add(1) < 3)
      Log("sl_vulkan_tags", "\"result\":" + std::to_string(int(tagResult)) + ",\"depth\":\"" + std::to_string(d.Width) + "x" +
          std::to_string(d.Height) + "/" + std::to_string(int(d.Format)) + "\",\"motion\":\"" + std::to_string(m.Width) + "x" +
          std::to_string(m.Height) + "/" + std::to_string(int(m.Format)) + "\",\"flags\":" + std::to_string(flags));
    if (tagResult != sl::Result::eOk) return;
    // No camera in NGX: as sl_host.hpp (a 60 degree projection, identity view, camera motion in the vectors,
    // zero orientation vectors so DLSS-G's automatic scene change detection stays off).
    constexpr float kFov = 1.0471976f, kNear = 0.1f, kFar = 10000.f;
    const float aspect = float(width) / float(height);
    DirectX::XMFLOAT4X4 projection, inverse, identity;
    const auto proj = DirectX::XMMatrixPerspectiveFovLH(kFov, aspect, inverted ? kFar : kNear, inverted ? kNear : kFar);
    DirectX::XMStoreFloat4x4(&projection, proj);
    DirectX::XMStoreFloat4x4(&inverse, DirectX::XMMatrixInverse(nullptr, proj));
    DirectX::XMStoreFloat4x4(&identity, DirectX::XMMatrixIdentity());
    sl::Constants c{};
    std::memcpy(&c.cameraViewToClip, &projection, sizeof(projection));
    std::memcpy(&c.clipToCameraView, &inverse, sizeof(inverse));
    std::memcpy(&c.clipToLensClip, &identity, sizeof(identity));
    std::memcpy(&c.clipToPrevClip, &identity, sizeof(identity));
    std::memcpy(&c.prevClipToClip, &identity, sizeof(identity));
    c.jitterOffset = {getFloat(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.f), getFloat(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.f)};
    c.mvecScale = {getFloat(NVSDK_NGX_Parameter_MV_Scale_X, 1.f) / float(motionExtent.width),
                   getFloat(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f) / float(motionExtent.height)};
    c.cameraPinholeOffset = {0.f, 0.f};
    c.cameraPos = {0.f, 0.f, 0.f};
    c.cameraUp = {0.f, 0.f, 0.f};
    c.cameraRight = {0.f, 0.f, 0.f};
    c.cameraFwd = {0.f, 0.f, 0.f};
    c.cameraNear = kNear;
    c.cameraFar = kFar;
    c.cameraFOV = kFov;
    c.cameraAspectRatio = aspect;
    c.depthInverted = inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    int reset = 0;
    p->Get(NVSDK_NGX_Parameter_Reset, &reset);
    c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.motionVectorsJittered = jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    if (setConstants(c, *current, sl::ViewportHandle{0}) == sl::Result::eOk) tagged.fetch_add(1, std::memory_order_relaxed);
  } catch (...) {}
}

int PanelState() noexcept {
  // sl_host.hpp's State values, so the panel shows both hosts alike.
  enum { kOff, kWaiting, kGameStreamline, kMissingFiles, kFailed, kReady, kSwapChain, kGenerating };
  if (!Wanted()) return kOff;
  if (waitsForDevice.load()) return kGameStreamline;  // the D3D12 host's status is the one to show
  std::string text;
  try { std::lock_guard guard(reportLock); text = report; } catch (...) { return kWaiting; }
  if (text.find("own Streamline") != std::string::npos) return kGameStreamline;
  if (text.find("missing") != std::string::npos) return kMissingFiles;
  for (const char* bad : {"failed", "did not", "lacks", "exception", "no room", "no graphics", "gave no", "not hosting"})
    if (text.find(bad) != std::string::npos) return kFailed;
  if (!Active()) return text == "not started" ? kWaiting : kFailed;
  if (!Routing() || !swapchainSeen.load()) return kReady;
  return optionsOn.load() && tagged.load() > 0 ? kGenerating : kSwapChain;
}
bool Fp16Hdr() noexcept { return Routing() && fp16Hdr.load(); }
std::string Describe() {
  std::lock_guard guard(reportLock);
  return report + "; evaluations " + std::to_string(evaluations.load()) + ", tagged " + std::to_string(tagged.load()) +
         ", presents " + std::to_string(presents.load());
}
}  // namespace mfgunlock::xemfg::native::slvk
