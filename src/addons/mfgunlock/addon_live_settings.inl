// SPDX-License-Identifier: MIT
// 1.13.1: the Dynamic MFG ceiling and the DLSS Frame Generation preset, changed while the game runs
// (live_settings.hpp), from the game's slSetConstants. Included by addon.cpp after addon_live_switch.inl, only in
// the native XeMFG build, which carries the instruction decoder; not a standalone file.
#ifndef MFGUNLOCK_ADDON_FRAGMENTS
#error "addon_live_settings.inl is included only by addon.cpp"
#endif

namespace livesettingsdrive {
namespace lv = mfgunlock::livesettings;
namespace drs = mfgunlock::drsoverride;
namespace fc = mfgunlock::framecount::internal;

inline void Log(const std::string& text, bool warning = false) {
  reshade::log::message(warning ? reshade::log::level::warning : reshade::log::level::info,
                        ("mfgunlock: live settings: " + text).c_str());
}
inline std::string FileName(HMODULE module) {
  wchar_t path[MAX_PATH]{};
  if (GetModuleFileNameW(module, path, MAX_PATH) == 0) return "unknown";
  return std::filesystem::path(path).filename().string();
}

// ---- The Dynamic MFG ceiling ----
// sl.dlss_g keeps its one driver profile read and compares it on every present. That copy is changed only where it
// holds what this addon answered or wrote. The game is inside slSetConstants here, so its Streamline is running.
struct Plugin {
  HMODULE module = nullptr;
  DWORD stamp = 0;
  dynamic_max_live::Layout layout{};
  uint32_t written = 0;
};
inline std::vector<Plugin> g_plugins;

inline void StepCeiling() {
  static uint32_t tried_target = 0, tried_reads = 0, tries = 0;
  static uint64_t next = 0;
  const uint32_t reads = drs::g_ceiling_reads.load(std::memory_order_acquire);
  if (reads == 0) return;  // no plug-in started yet: its read takes the choice
  const uint32_t driver = drs::g_driver_value.load(std::memory_order_relaxed);
  const uint32_t target = drs::CeilingValue(drs::g_max_multiplier.load(std::memory_order_relaxed),
                                            driver == UINT32_MAX ? 0 : driver);
  if (target == drs::g_answered_value.load(std::memory_order_relaxed)) {
    lv::g_ceiling_needs_restart.store(false, std::memory_order_relaxed);
    return;
  }
  if (tried_target != target || tried_reads != reads) {
    tried_target = target;
    tried_reads = reads;
    tries = 0;
    next = 0;
  }
  const uint64_t now = GetTickCount64();
  if (tries >= 10 || now < next) return;
  ++tries;
  next = now + 200;

  std::vector<HMODULE> modules(1024);
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes))
    return;
  modules.resize((std::min)(modules.size(), static_cast<size_t>(bytes / sizeof(HMODULE))));
  uint32_t applicable = 0, written = 0;
  std::string failure = "no_plugin";
  for (HMODULE module : modules) {
    // Any Streamline plug-in: the driver's own updates of sl.dlss_g have names like 190_E658703.dll.
    HMODULE held = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(module), &held)) continue;
    const struct Reference {
      HMODULE module;
      ~Reference() { FreeLibrary(module); }
    } reference{held};
    if (held != module || GetProcAddress(module, "slGetPluginFunction") == nullptr) continue;
    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const DWORD stamp = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
                            base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew)->FileHeader.TimeDateStamp;
    auto plugin = std::find_if(g_plugins.begin(), g_plugins.end(),
                               [&](const Plugin& p) { return p.module == module && p.stamp == stamp; });
    if (plugin == g_plugins.end()) {
      g_plugins.push_back({module, stamp, dynamic_max_live::Decode(module), 0});
      plugin = std::prev(g_plugins.end());
      if (plugin->layout.failure != dynamic_max_live::Failure::eNoKey)
        Log("Dynamic MFG ceiling in " + FileName(module) + ": " + dynamic_max_live::FailureName(plugin->layout.failure) + ".");
    }
    if (plugin->layout.failure == dynamic_max_live::Failure::eNoKey) continue;
    dynamic_max_live::Result result;
    result.failure = plugin->layout.failure;
    if (plugin->layout)
      result = dynamic_max_live::Write(module, plugin->layout,
                                       drs::g_ceiling_given.load(std::memory_order_relaxed) |
                                           (plugin->written != 0 ? 1u << plugin->written : 0u),
                                       target);
    // Loaded and never started: Streamline runs another copy, or this one's read takes the choice.
    if (result.failure == dynamic_max_live::Failure::eNoContext || result.failure == dynamic_max_live::Failure::eNotRead)
      continue;
    ++applicable;
    if (result.failure == dynamic_max_live::Failure::eNone) {
      plugin->written = target;
      ++written;
    } else {
      failure = dynamic_max_live::FailureName(result.failure);
    }
  }
  if (applicable != 0 && written == applicable) {
    drs::g_answered_value.store(target, std::memory_order_relaxed);
    lv::g_ceiling_needs_restart.store(false, std::memory_order_relaxed);
    Log("Dynamic MFG goes up to " + std::to_string(target + 1) + "x now.");
  } else if (tries >= 10) {
    lv::g_ceiling_needs_restart.store(true, std::memory_order_relaxed);
    Log("the Dynamic MFG ceiling could not change while the game runs (" + failure + "); it applies after a restart.", true);
  }
}

// ---- The frame generation preset ----
using CachedReadFn = bool (*)(uint32_t, uint32_t*);
using EndpointCreateFn = uint32_t (*)(void*, void*, void*, void*, uintptr_t, uintptr_t);
using EndpointEvaluateFn = uint32_t (*)(void*, void*, void*, void*);
struct Provider {
  HMODULE module = nullptr;
  dlssg_preset::config::Layout layout{};
  void* read = nullptr;      // trampolines
  void* create = nullptr;
  void* evaluate = nullptr;
  std::atomic<uint64_t> evaluated_ms{0};
  bool ready = false;
};
constexpr size_t kProviders = std::size(drs::g_fg_preset_readers);
inline Provider g_providers[kProviders];
// The preset the provider is given from now on; UINT32_MAX: nothing changed yet, its own read stands.
inline std::atomic<uint32_t> g_latched{UINT32_MAX};
inline std::atomic<uint64_t> g_configuration_reads{0};
inline std::atomic_bool g_restored{false};
// Shared by the provider's endpoint calls; the emptied configuration only appears with it held alone.
inline SRWLOCK g_endpoint_lock = SRWLOCK_INIT;
inline thread_local int t_endpoint_depth = 0;
struct EndpointScope {
  EndpointScope() {
    if (t_endpoint_depth++ == 0) AcquireSRWLockShared(&g_endpoint_lock);
  }
  ~EndpointScope() {
    if (--t_endpoint_depth == 0) ReleaseSRWLockShared(&g_endpoint_lock);
  }
};

template <size_t I>
__declspec(noinline) bool HookedCachedRead(uint32_t id, uint32_t* value) {
  Provider& p = g_providers[I];
  const auto caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
  const auto real = reinterpret_cast<CachedReadFn>(p.read);
  const uint32_t latched = g_latched.load(std::memory_order_acquire);
  if (id != drs::kFgPresetSelection || value == nullptr || latched == UINT32_MAX) return real(id, value);
  bool result = true;
  if (latched != 0) {
    *value = latched;
  } else if (drs::g_fg_preset_answered.load(std::memory_order_relaxed)) {
    // Back to the game's: the provider's cache holds this addon's first answer, so the driver's is given again.
    result = drs::g_fg_preset_driver_found.load(std::memory_order_relaxed);
    if (result) *value = drs::g_fg_preset_driver.load(std::memory_order_relaxed);
  } else {
    result = real(id, value);
  }
  if (caller == p.layout.configurationReturn) {
    drs::g_fg_preset_read.store(result ? *value : 0, std::memory_order_relaxed);
    g_configuration_reads.fetch_add(1, std::memory_order_release);
  }
  return result;
}
template <size_t I>
uint32_t HookedEndpointCreate(void* a, void* b, void* c, void* d, uintptr_t e, uintptr_t f) {
  Provider& p = g_providers[I];
  const auto real = reinterpret_cast<EndpointCreateFn>(p.create);
  if (t_endpoint_depth == 0 && *p.layout.slot == nullptr) {
    // The first after a change replaces the configuration and frees the old one: alone, so no evaluation uses it.
    AcquireSRWLockExclusive(&g_endpoint_lock);
    ++t_endpoint_depth;
    const uint32_t result = real(a, b, c, d, e, f);
    --t_endpoint_depth;
    ReleaseSRWLockExclusive(&g_endpoint_lock);
    return result;
  }
  const EndpointScope scope;
  return real(a, b, c, d, e, f);
}
template <size_t I>
uint32_t HookedEndpointEvaluate(void* a, void* b, void* c, void* d) {
  const EndpointScope scope;
  Provider& p = g_providers[I];
  // A feature that outlived the release: it gets its configuration back (its owner still holds the object).
  if (*p.layout.slot == nullptr && p.layout.slot[1] != nullptr) {
    void* const object = static_cast<uint8_t*>(p.layout.slot[1]) + 16;
    if (InterlockedCompareExchangePointer(p.layout.slot, object, nullptr) == nullptr)
      g_restored.store(true, std::memory_order_release);
  }
  p.evaluated_ms.store(GetTickCount64(), std::memory_order_release);
  return reinterpret_cast<EndpointEvaluateFn>(p.evaluate)(a, b, c, d);
}
struct Detours {
  void *read, *create, *evaluate;
};
template <size_t... I>
constexpr auto MakeDetours(std::index_sequence<I...>) {
  return std::array<Detours, sizeof...(I)>{Detours{reinterpret_cast<void*>(&HookedCachedRead<I>),
                                                   reinterpret_cast<void*>(&HookedEndpointCreate<I>),
                                                   reinterpret_cast<void*>(&HookedEndpointEvaluate<I>)}...};
}

// Every provider that read the preset, recognized and hooked; only once a change is asked for.
inline bool PrepareProviders() {
  static const auto detours = MakeDetours(std::make_index_sequence<kProviders>{});
  static bool refused = false;
  bool any = false;
  if (!EnsureResident()) return false;  // the hooks below stay: never from a copy ReShade unloads
  for (size_t i = 0; i < kProviders && !refused; ++i) {
    const HMODULE module = drs::g_fg_preset_readers[i].load(std::memory_order_acquire);
    if (module == nullptr) break;
    any = true;
    Provider& p = g_providers[i];
    if (p.ready) continue;
    HMODULE pinned = nullptr;
    void* const reader = dlssg_preset::FindCachedReader(module);
    p.layout = dlssg_preset::config::Discover(module, reader);
    if (p.layout.slot == nullptr ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(module), &pinned) || pinned != module) {
      Log(FileName(module) + " is not recognized; the frame generation preset applies after a restart.", true);
      refused = true;
      break;
    }
    p.module = module;
    p.read = reader;
    p.create = reinterpret_cast<void*>(p.layout.create.begin);
    p.evaluate = reinterpret_cast<void*>(p.layout.evaluate.begin);
    if (!mfgunlock::hook::InstallOne(&p.create, detours[i].create) ||
        !mfgunlock::hook::InstallOne(&p.evaluate, detours[i].evaluate) ||
        !mfgunlock::hook::InstallOne(&p.read, detours[i].read)) {
      Log("the hooks in " + FileName(module) + " did not go in; the frame generation preset applies after a restart.", true);
      refused = true;
      break;
    }
    p.ready = true;
    Log(FileName(module) + " recognized; the frame generation preset changes without a restart.");
  }
  return any && !refused;
}
inline bool Configured() {
  for (const Provider& p : g_providers)
    if (p.ready && *p.layout.slot != nullptr) return true;
  return false;
}
// The provider's next feature reads its configuration again, with `preset`.
inline bool Latch(uint32_t preset) {
  if (!TryAcquireSRWLockExclusive(&g_endpoint_lock)) return false;
  bool ok = true;
  for (Provider& p : g_providers) {
    if (!p.ready) continue;
    dlssg_preset::config::ResetState state;
    ok = ok && dlssg_preset::config::ReadResetState(p.layout, state) && dlssg_preset::config::Reset(p.layout, state);
  }
  if (ok) g_latched.store(preset, std::memory_order_release);
  ReleaseSRWLockExclusive(&g_endpoint_lock);
  return ok;
}

inline lv::Machine g_machine;
inline bool PresetBusy() { return g_machine.stage != lv::Stage::kIdle; }
inline uint32_t g_target = 0;

inline void SendOnAgain() {
  fc::g_switch_hold.store(false, std::memory_order_release);
  if (fc::g_game_fg_on.load(std::memory_order_acquire)) fc::SwitchSendOn();
}
inline void Refuse(const char* why) {
  lv::g_preset_needs_restart.store(true, std::memory_order_release);
  Log(std::string("the frame generation preset did not change: ") + why + "; it applies after a restart.", true);
}

inline void StepPreset() {
  static uint64_t off_ms = 0, reads_before = 0;
  static bool tracked = false;
  const uint32_t selected = drs::g_fg_preset.load(std::memory_order_relaxed);
  const uint32_t in_use = drs::g_fg_preset_startup.load(std::memory_order_relaxed);
  if (!PresetBusy() && selected == in_use) {
    lv::g_preset_needs_restart.store(false, std::memory_order_relaxed);
    return;
  }
  if (!PresetBusy() && lv::g_preset_needs_restart.load(std::memory_order_acquire)) return;

  lv::Observed o;
  o.now = GetTickCount64();
  o.differs = selected != in_use;
  o.fg_on = fc::g_game_fg_on.load(std::memory_order_acquire) && fc::g_game_options_valid.load(std::memory_order_acquire);
  if (!PresetBusy()) {
    // XMX does not use NVIDIA's provider: the choice waits for a session, or a live switch, that does.
    if (mfgunlock::liveswitch::XmxSelected(mfgunlock::xmx::generator::Enabled())) return;
    // Its first read takes the choice (drs_override.hpp); one that came before the hook was not seen.
    static uint64_t unread_since = 0;
    if (drs::g_fg_preset_read.load(std::memory_order_acquire) == UINT32_MAX) {
      if (!o.fg_on || unread_since == 0) unread_since = o.now;
      if (o.now - unread_since > 5000) Refuse("NVIDIA's runtime read it before MFG Unlock could answer");
      return;
    }
    if (mfgunlock::framecount::g_force_fg_enabled.load(std::memory_order_relaxed))
      return Refuse("frame generation comes from MFG Unlock's Add frame generation");
    if (mfgunlock::xmx::preada::Admitted()) return Refuse("on RTX 20/30 the generator is MFG Unlock's own preparation");
    if (g_render_api.load(std::memory_order_relaxed) == DetectedRenderApi::kVulkan) return Refuse("this is a Vulkan game");
    if (!PrepareProviders()) {
      lv::g_preset_needs_restart.store(true, std::memory_order_release);
      return;
    }
    o.supported = true;
    o.configured = Configured();
    if (o.configured && o.fg_on == false && fc::g_game_options_old.load(std::memory_order_acquire))
      return Refuse("the game's Streamline is too old");
  } else {
    o.supported = true;
    o.read = g_configuration_reads.load(std::memory_order_acquire) != reads_before;
    uint64_t last = off_ms;
    for (const Provider& p : g_providers) last = (std::max)(last, p.evaluated_ms.load(std::memory_order_acquire));
    // NGX's record of the feature when its hooks were in from the start; else a pause in its evaluations.
    o.released = tracked ? g_nvidia_fg_live.load(std::memory_order_acquire) == 0 && o.now >= last + 100
                         : o.now >= last + lv::kQuietMs;
  }
  switch (lv::Step(g_machine, o)) {
    case lv::Action::kLatch:
      if (!Latch(selected)) return;  // an endpoint call is running: the next frame
      drs::g_fg_preset_startup.store(selected, std::memory_order_relaxed);
      Log("the next frame generation the game starts uses the new preset.");
      break;
    case lv::Action::kSendOffAndFree: {
      tracked = g_nvidia_fg_live.load(std::memory_order_acquire) > 0;
      g_restored.store(false, std::memory_order_relaxed);
      fc::g_switch_hold.store(true, std::memory_order_release);
      const sl::Result result = fc::SwitchSendOffAndFree();
      off_ms = GetTickCount64();
      if (result != sl::Result::eOk) {
        g_machine = {};
        SendOnAgain();
        Refuse("Streamline refused frame generation Off or the release");
      }
      break;
    }
    case lv::Action::kLatchAndSendOn:
      reads_before = g_configuration_reads.load(std::memory_order_acquire);
      g_target = selected;
      if (!Latch(selected)) {
        g_machine = {};
        SendOnAgain();
        Refuse("the provider's configuration is in use");
        break;
      }
      SendOnAgain();
      break;
    case lv::Action::kRestoreOn:
      SendOnAgain();
      break;
    case lv::Action::kGiveUp:
      SendOnAgain();
      Refuse("frame generation was not released");
      break;
    case lv::Action::kFinished:
      drs::g_fg_preset_startup.store(g_target, std::memory_order_relaxed);
      Log("frame generation runs with " +
          (g_target == 0 ? std::string("the game's or the driver's preset")
                         : std::string("preset ") + drs::FgPresetLetter(g_target)) + " now.");
      break;
    case lv::Action::kNotRead:
      Refuse(g_restored.load(std::memory_order_acquire) ? "frame generation kept its feature"
                                                        : "NVIDIA's runtime did not read the new preset");
      break;
    default:
      break;
  }
}

inline bool SwitchBusy() {
  const auto stage = livedrive::g_machine.stage;
  return stage == mfgunlock::liveswitch::Stage::kStart || stage == mfgunlock::liveswitch::Stage::kReleasing ||
         stage == mfgunlock::liveswitch::Stage::kConfirming;
}
// Once per slSetConstants of the game. One of the two recreations at a time.
inline void Step() {
  static std::atomic_flag running = ATOMIC_FLAG_INIT;
  if (running.test_and_set(std::memory_order_acquire)) return;
  if (mfgunlock::liveswitch::SettingOn() && !PresetBusy()) livedrive::Step();
  if (!SwitchBusy()) StepPreset();
  StepCeiling();
  running.clear(std::memory_order_release);
}
}  // namespace livesettingsdrive

void LiveSettingsStep() { livesettingsdrive::Step(); }
