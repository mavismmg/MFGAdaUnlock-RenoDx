// SPDX-License-Identifier: MIT
// 2.0.0: DLSS and frame generation in games without DLSS (scene_feed/feed_host.hpp): what the feed asks of the addon,
// the device events, and the panel's part in "Games without frame generation". Included by addon.cpp; not a standalone
// file.
#ifndef MFGUNLOCK_ADDON_FRAGMENTS
#error "addon_scene_feed.inl is included only by addon.cpp"
#endif

namespace scenefeeddrive {
#if defined(MFGUNLOCK_NATIVE_XEMFG)
namespace sf = mfgunlock::scenefeed;

inline bool OptionOn() {
  static const bool on = [] {
    const auto ini = mfgunlock::backend::Directory() / L"MFGAdaUnlock.ini";
    return !mfgunlock::support::g_safe_mode.load(std::memory_order_relaxed) &&
           !mfgunlock::startguard::LeaveOut(mfgunlock::backend::Directory()) &&
           (GetPrivateProfileIntW(L"DLSSG", L"AddFrameGeneration", 0, ini.c_str()) != 0 ||
            GetPrivateProfileIntW(L"DLSSG", L"HostStreamline", 0, ini.c_str()) != 0) &&
           (mfgunlock::backend::active == mfgunlock::backend::Kind::DlssG ||
            mfgunlock::backend::active == mfgunlock::backend::Kind::XeMfg);
  }();
  return on;
}
inline bool Xemfg() { return mfgunlock::backend::active == mfgunlock::backend::Kind::XeMfg; }

inline void Log(const wchar_t* line) {
  if (line == nullptr) return;
  const std::string text = "mfgunlock: " + mfgunlock::system::Utf8(line);
  reshade::log::message(reshade::log::level::info, text.c_str());
}
inline bool OptiScaler() {
  for (const auto& found : mfgunlock::fgconflicts::Scan())
    if (found.mod == mfgunlock::fgconflicts::Mod::kOptiScaler) return true;
  return false;
}
inline void OnUpscalerCall(const sf::UpscalerCall& call) {
  if (Xemfg()) {
    uint64_t submission = 0;
    mfgunlock::xemfg::native::scene::Tag(call.list, call.frame, submission);
  } else {
    mfgunlock::slhost::BeforeUpscaler(call);
  }
}

// At load, for either backend; nothing of the feed runs before a device exists.
inline void Startup() {
  sf::Callbacks callbacks;
  callbacks.log = &Log;
  callbacks.wanted = &OptionOn;
  callbacks.xemfg = &Xemfg;
  callbacks.optiscaler = [] {
    static const bool detected = OptiScaler();  // it loads with the game, before a device exists
    return detected;
  };
  callbacks.xefg_is_ours = [] { return Xemfg() || mfgunlock::xmx::generator::Enabled(); };
  callbacks.streamline_folder = [] { return mfgunlock::sllocation::Ours().folder.wstring(); };
  callbacks.interposer_loaded = [](HMODULE module) {
    mfgunlock::slmodule::HostLoaded(module);
    mfgunlock::slexit::Watch(module);
  };
  callbacks.before_chain = &mfgunlock::slhost::internal::BeforeChain;
  callbacks.game_frame = [] {
    if (const auto notify = mfgunlock::slhost::internal::on_game_frame.load(std::memory_order_relaxed)) notify();
  };
  callbacks.format_changes = [] { return mfgunlock::scguard::g_changes.load(std::memory_order_acquire); };
  callbacks.xemfg_tag = [](ID3D12GraphicsCommandList* list, const sf::XemfgFrame& frame, uint64_t& submission) {
    return mfgunlock::xemfg::native::scene::Tag(list, frame, submission);
  };
  callbacks.xemfg_cancel = [](uint64_t submission) { mfgunlock::xemfg::native::scene::Cancel(submission); };
  callbacks.xemfg_reversed = &mfgunlock::xemfg::native::scene::Reversed;
  callbacks.upscaler_call = &OnUpscalerCall;
  callbacks.before_vulkan_chain = [] {
    if (Xemfg()) mfgunlock::xemfg::native::InstallForScene();
    else sf::InstallFactoryHooks();
  };
  callbacks.prepare_drs = [] {
    mfgunlock::drsoverride::g_feed_read.store(&sf::OnDrsRead, std::memory_order_release);
    mfgunlock::drsoverride::TryInstall(true);
    return mfgunlock::drsoverride::g_hooked.load(std::memory_order_acquire);
  };
  callbacks.discover_ngx = &mfgunlock::ngx11::TryInstall;
  sf::Initialize(callbacks);
}
// True: the feed serves this process, so Streamline is not hosted for the game's DLSS.
inline bool OnDevice(reshade::api::device* device) {
  if (device == nullptr || !OptionOn()) return false;
  const auto api = device->get_api();
  if (api == reshade::api::device_api::d3d12) sf::OnDevice12(reinterpret_cast<ID3D12Device*>(device->get_native()));
  else if (api == reshade::api::device_api::d3d11) sf::OnDevice11();
  else return false;
  return sf::Wanted();
}
inline bool Seated() { return OptionOn() && sf::SeatChainUp(); }
inline std::string Describe() { return sf::Describe(); }
#else
inline void Startup() {}
inline bool OnDevice(reshade::api::device*) { return false; }
inline bool Seated() { return false; }
#endif
}  // namespace scenefeeddrive
// Now and then, from the game's presents: NGX's DirectX 11 functions, for the DLSS preset (the feed looks by itself).
void TryInstallNgx11() {
#if defined(MFGUNLOCK_NATIVE_XEMFG)
  if (mfgunlock::ngx11::g_installed.load(std::memory_order_acquire) ||
      g_render_api.load(std::memory_order_relaxed) != DetectedRenderApi::kD3D11 ||
      mfgunlock::dlsspreset::g_selected.load(std::memory_order_relaxed) == 0 ||
      GetModuleHandleW(L"_nvngx.dll") == nullptr || !EnsureResident())
    return;
  mfgunlock::ngx11::TryInstall();
#endif
}
bool SceneFeedOnDevice(reshade::api::device* device) { return scenefeeddrive::OnDevice(device); }
#if defined(MFGUNLOCK_NATIVE_XEMFG)
// The 64-bit helper of a 32-bit game (scene_feed/game32/) finds this module by this name.
extern "C" __declspec(dllexport) int MFGUnlockServe32(HANDLE map, HANDLE ask, HANDLE answer, HANDLE game) {
  return mfgunlock::scenefeed::Serve32(map, ask, answer, game);
}
// 32-bit games: the helper started by hand. NVIDIA's files have to be there before the game can show the panel that installs
// them, so the panel's installer opens here. 0: it is open, and waits for this process to end as it would for the game.
extern "C" __declspec(dllexport) int MFGUnlockSetup32(char* message, size_t count) {
  mfgunlock::dependencies::RepairStreamline();
  for (int i = 0; i < 600; ++i) {
    Sleep(50);
    const auto status = mfgunlock::dependencies::StreamlineSnapshot();
    if (status.helperRunning) return 0;
    if (status.message.empty()) continue;
    strncpy_s(message, count, status.message.c_str(), _TRUNCATE);
    return 1;
  }
  return 1;
}
#endif
