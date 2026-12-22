#pragma once
// slota.1: what NVIDIA's driver cache (the NGX download store, C:\ProgramData\NVIDIA\NGX\models) holds for the
// SceneFeed DLSS-G seat, read the way Streamline 2.14 reads it (sl.ota/ota.cpp readServerManifest and
// getOTAPluginForFeature). Streamline makes the real choice inside slInit; this only says beforehand whether there is a
// set for it to choose, so the seat can start without the plug-ins in its folder and the menu can say what is missing.
//
// The manifest, nvngx_config.txt at the cache root, has one section per download:
//   [sl_dlss_g_0]                  Streamline plug-in, API major 0 (every 2.x interposer asks for _0)
//   app_E658703 = 2.14.16          the default set (CMS id 0 hashed); 0.0.0 means "known, not downloaded"
//   [dlssg]
//   app_E658700 = 310.9.16         a model from NVIDIA's override channel (CMS id 3 hashed: the NVIDIA app's latest)
// and each download sits at <section>\versions\<id>\files\, where id = major<<16 | minor<<8 | build in decimal
// (sl::Version::toWStrOTAId). Plug-ins are <GPU architecture, 3 hex digits>_E658703.dll, one build per architecture;
// models are <architecture>_E658700.bin. (CMS ids are hashed as id ^ 0xE658703, sl.ota hashCmsId.)
//
// slota.2: the models. The seat ships no model, and NGX gives an app that ships none the override channel's when it
// has one and the NVIDIA app's DLSS override is on (V1.8.1, model_override_policy.h: the slota.1 run in Subnautica
// loaded dlssg\...\160_E658700.bin on a PC with it on; the seat now answers for it), and otherwise the driver's own
// nvngx_dlssg.dll beside nvngx_update.exe in the driver store ("driver fallback snippet"; 310.2.1 on driver 621.24).
// So DLSS-G needs no download of a model; DLSS Super Resolution has no such fallback. And the plug-ins: a PC that has
// none gets them from NVIDIA's updater, run as Streamline runs it (sl.ota checkForOTA); the seat starts on the next
// launch.
//
// V1.8 alpha.43: the DLSS Super Resolution model too. For an app that ships none, NGX neither takes the cached model
// nor runs its updater without that override ("app ships no snippet and has no override enabled - not launching the
// NGX Updater"). So a PC without the model has NVIDIA's updater fetch it into
// the cache, as NGX's own launch of it would; DLSS runs from the next launch. sl.interposer.dll stays the one file
// a player adds: the driver and the updater never carry it.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <string>
#include <string_view>

namespace scene_feed::driver_cache
{
struct Version
{
    uint32_t major = 0, minor = 0, build = 0;
    bool Zero() const noexcept { return !major && !minor && !build; }
};

// The folder name of a version under <section>\versions.
inline std::wstring VersionFolder(const Version& version)
{
    return std::to_wstring((uint64_t(version.major) << 16) | (uint64_t(version.minor) << 8) | version.build);
}

// The version the manifest lists for `section` under `key` (app_E658703 for plug-ins, app_E658700 for models), or a
// zero version when the section or the key is absent or unreadable. Section names are matched whole, so [sl_dlss_0]
// never answers for [sl_dlss_g_0] or [sl_dlss_override_0].
inline Version ManifestVersion(std::string_view text, std::string_view section, std::string_view key) noexcept
{
    bool inSection = false;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.empty()) continue;
        if (line.front() == '[') {
            inSection = line.size() == section.size() + 2 && line.back() == ']' && line.substr(1, section.size()) == section;
            continue;
        }
        if (!inSection || line.size() <= key.size() || line.substr(0, key.size()) != key) continue;
        std::string_view rest = line.substr(key.size());
        while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
        if (rest.empty() || rest.front() != '=') continue;
        rest.remove_prefix(1);
        while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
        uint32_t parts[3]{};
        size_t part = 0;
        bool digits = false;
        for (char c : rest) {
            if (c >= '0' && c <= '9') {
                if (parts[part] > 100000000u) return {};
                parts[part] = parts[part] * 10u + uint32_t(c - '0');
                digits = true;
            } else if (c == '.' && digits && part < 2) {
                ++part;
                digits = false;
            } else {
                return {};
            }
        }
        if (part != 2 || !digits) return {};
        return {parts[0], parts[1], parts[2]};
    }
    return {};
}

constexpr const char* kPluginKey = "app_E658703";
constexpr const char* kModelKey = "app_E658700";
constexpr const wchar_t* kPluginSuffix = L"_E658703.dll";
constexpr const wchar_t* kModelSuffix = L"_E658700.bin";

// The Streamline plug-ins the seat asks for, sl.common first (Streamline loads it first), DLSS Super Resolution last
// (optional). Streamline takes downloaded plug-ins all or nothing over the features it is asked to load.
constexpr const char* kPluginSections[] = {"sl_common_0", "sl_dlss_g_0", "sl_reflex_0", "sl_pcl_0"};
constexpr const char* kDlssPluginSection = "sl_dlss_0";
constexpr const char* kDlssgModelSection = "dlssg";
constexpr const char* kDlssModelSection = "dlss";

// What the cache offers the seat.
struct Offer
{
    bool plugins = false;      // every one of kPluginSections, listed and on disk
    bool dlssPlugin = false;   // sl_dlss_0, listed and on disk
    bool dlssgModel = false;   // dlssg, listed and on disk
    bool dlssModel = false;    // dlss, listed and on disk
};

// What the driver itself has, outside the cache (slota.2).
struct Driver
{
    bool dlssg = false;     // its own nvngx_dlssg.dll, NGX's fallback, of a version the provider policy takes
    bool updater = false;   // its nvngx_update.exe can fetch the plug-ins: in the driver store, a driver from 565 on
                            // (-bootstrap on -api update), and the GPU's architecture known
};

// Where the seat's plug-ins and models come from, given what its folder holds and what the cache offers.
// driverFiles: the [SceneFeed] DriverFiles switch (on by default). Off, the seat runs on its folder alone, as before.
struct Plan
{
    bool usable = false;          // the seat can start
    bool driverPlugins = false;   // slInit asks for downloaded plug-ins (eLoadDownloadedPlugins)
    bool allowDownload = false;   // slInit lets Streamline ask NGX to fetch updates for the next start (eAllowOTA)
    bool dlss = false;            // DLSS Super Resolution is one of the features to load
    bool driverDlssg = false;     // no DLSS-G model downloaded or in the folder: NGX runs the driver's own (slota.2)
    bool download = false;        // not usable for want of the plug-ins: run NVIDIA's updater for them now (slota.2)
    bool downloadDlss = false;    // no DLSS model in the cache or the folder: NVIDIA's updater fetches it (alpha.43)
    bool askDlss = false;         // the DLSS model is the cache's: NGX must read the DLSS override as on (V1.8.1)
    bool askDlssg = false;        // the folder has no DLSS-G model: the same; with none cached NGX's updater fetches one
    const char* missing = "";     // when not usable: the first thing missing, for the menu and the log
};

struct Folder
{
    bool interposer = false;
    bool plugins = false;      // sl.common, sl.dlss_g, sl.reflex and sl.pcl
    bool dlssgModel = false;   // nvngx_dlssg.dll
    bool dlssPlugin = false;   // sl.dlss.dll
    bool dlssModel = false;    // nvngx_dlss.dll
    const char* firstMissingPlugin = "missing_sl.common.dll";   // when plugins is false
};

inline Plan Choose(const Folder& folder, const Offer& cache, bool driverFiles, const Driver& driver = {}) noexcept
{
    Plan plan;
    if (!folder.interposer) {
        plan.missing = "missing_sl.interposer.dll";
        return plan;
    }
    if (!driverFiles) {
        if (!folder.plugins) { plan.missing = folder.firstMissingPlugin; return plan; }
        if (!folder.dlssgModel) { plan.missing = "missing_nvngx_dlssg.dll"; return plan; }
        plan.usable = true;
        plan.dlss = folder.dlssPlugin && folder.dlssModel;
        return plan;
    }
    // Downloads are always allowed with the switch on: a PC whose cache is incomplete gets it filled for next time.
    plan.allowDownload = true;
    plan.driverPlugins = cache.plugins;
    const bool dlssModel = cache.dlssModel || folder.dlssModel;
    // alpha.43: the DLSS model is fetched whatever else is missing (after the plug-ins, one updater at a time).
    plan.downloadDlss = driver.updater && !dlssModel;
    if (!cache.plugins && !folder.plugins) {
        plan.download = driver.updater;
        plan.missing = driver.updater ? "driver_files_downloading" : "driver_files_not_downloaded";
        return plan;
    }
    if (!cache.dlssgModel && !folder.dlssgModel && !driver.dlssg) { plan.missing = "driver_files_not_downloaded"; return plan; }
    plan.usable = true;
    plan.driverDlssg = !cache.dlssgModel && !folder.dlssgModel;
    // With downloaded plug-ins, sl.dlss must come from the cache too: asking for DLSS when the cache lacks it would
    // make Streamline drop the whole downloaded set and look only in the folder.
    plan.dlss = dlssModel && (cache.plugins ? cache.dlssPlugin : folder.dlssPlugin);
    plan.askDlss = plan.dlss && !folder.dlssModel;
    plan.askDlssg = !folder.dlssgModel;
    return plan;
}

// ---- NVIDIA's updater (slota.2)
// How a download the seat asked for stands. The seat starts on the launch after one that fetched the plug-ins:
// Streamline reads the cache once, inside slInit.
enum class Download : uint32_t
{
    eNone = 0,      // not asked for, or the updater could not be started
    eRunning = 1,   // the updater is running
    eFetched = 2,   // it finished and the cache now holds the plug-ins
    eFailed = 3,    // it finished and the cache still lacks them (offline, or NVIDIA's servers said no)
};
inline const char* DownloadReason(Download download) noexcept
{
    switch (download) {
    case Download::eRunning: return "driver_files_downloading";
    case Download::eFetched: return "driver_files_downloaded";
    default: return "driver_files_not_downloaded";
    }
}
// alpha.43: the same for the DLSS model, as DLSS Super Resolution's reason.
inline const char* DlssDownloadReason(Download download) noexcept
{
    switch (download) {
    case Download::eRunning: return "dlss_downloading";
    case Download::eFetched: return "dlss_downloaded";
    default: return "dlss_not_downloaded";
    }
}

// The driver's version as NVIDIA states it (621.24 -> 62124) from a driver file's Windows version (32.0.16.2124):
// the last digit of the third part and the fourth part.
constexpr uint32_t DriverVersion(uint32_t third, uint32_t fourth) noexcept
{
    return fourth < 10000 ? (third % 10) * 10000 + fourth : 0;
}
// -bootstrap on -api update came with the 565 drivers (sl.ota checkForOTA); earlier ones need a separate bootstrap
// call the seat does not make.
constexpr uint32_t kUpdaterMinimumDriver = 56500;

// startnote.1: older NGX cores look for the process's own nvngx_dlssg.dll first, and without one try neither the cache
// nor the driver's fallback, so they never read the DLSS override (model_override_policy.h) either: _nvngx.dll 616.64,
// and 617.14 in a log (AC Valhalla, RTX 4070). 621.24 is the oldest one known to go on without it.
constexpr uint32_t kModelFromCacheDriver = 62124;
// olddriver.1: the models such a core gets a copy of (model_copies.h), those the seat's folder lacks. Once it finds one it
// goes on as a newer core does: it reads the override and takes the download itself.
struct Copies
{
    bool dlssg = false, dlss = false;
};
constexpr Copies CopiesFor(const Plan& plan, uint32_t driver) noexcept
{
    if (!plan.usable || !driver || driver >= kModelFromCacheDriver) return {};
    return {plan.askDlssg, plan.askDlss};
}
// Whether that is why NGX has no DLSS-G. `modelGiven`: there is one in the seat's folder, or a copy. `readable`: the
// override's read hook was in place, so `reads` counts them all.
constexpr bool NeedsModelInFolder(bool modelGiven, bool readable, uint32_t reads, uint32_t driver) noexcept
{
    return !modelGiven && readable && !reads && driver && driver < kModelFromCacheDriver;
}

// The updater's arguments for the Streamline plug-ins, as Streamline 2.14 passes them (sl.ota checkForOTA: CMS id 0,
// the SDK bundle for API major 0, this GPU's architecture as three upper-case hex digits, optional updates included).
// Empty for an architecture that does not fit.
inline std::wstring UpdaterArguments(uint32_t architecture)
{
    if (!architecture || architecture > 0xFFF) return {};
    wchar_t text[128]{};
    if (swprintf(text, std::size(text), L"-cmsid 0 -feature sl_sdk_0 -api update -type zip -gpuarch 0x%03X -bootstrap -optional",
            architecture) <= 0)
        return {};
    return text;
}

// alpha.43: the updater's arguments for a model NGX gives an app that ships none: the generic channel, CMS id 3
// (app_E658700 in the manifest), type bin (the updater's default, "as used by DLSS"), in the order NGX's own launch
// of the updater uses. Models are filed under architecture 0x160, the first RTX one, for every RTX GPU: an RTX 40's
// cache holds 160_E658700.bin for dlss, dlssd and dlssg, and the updater's getpath finds the DLSS model under 0x160
// only (checkforupdate: 0x160 "no new version, 310.9.16", 0x190 "new version"). Empty for a feature name the updater
// would refuse.
constexpr uint32_t kGenericCmsId = 3;
constexpr uint32_t kModelArchitecture = 0x160;
inline std::wstring ModelUpdaterArguments(std::string_view feature)
{
    if (feature.empty() || feature.size() > 32) return {};
    std::wstring name;
    for (char c : feature) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return {};
        name += wchar_t(c);
    }
    wchar_t text[128]{};
    if (swprintf(text, std::size(text), L"-api update -cmsid %u -feature %ls -gpuarch 0x%03X -bootstrap", kGenericCmsId,
            name.c_str(), kModelArchitecture) <= 0)
        return {};
    return text;
}

// Whether `path` (a full path) lies inside the driver store, <system directory>\DriverStore\FileRepository\, where
// every driver since the DCH ones (all from 565 on) keeps NGX. Case is ignored; `systemDirectory` has no slash at
// its end.
inline bool InDriverStore(std::wstring_view path, std::wstring_view systemDirectory) noexcept
{
    constexpr std::wstring_view kStore = L"\\DriverStore\\FileRepository\\";
    if (systemDirectory.empty() || path.size() <= systemDirectory.size() + kStore.size()) return false;
    const auto lower = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? wchar_t(c - L'A' + L'a') : c; };
    const auto same = [&](std::wstring_view a, std::wstring_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (lower(a[i]) != lower(b[i])) return false;
        return true;
    };
    if (!same(path.substr(0, systemDirectory.size()), systemDirectory)) return false;
    if (!same(path.substr(systemDirectory.size(), kStore.size()), kStore)) return false;
    // Nothing that climbs back out.
    return path.find(L"..") == std::wstring_view::npos;
}
}
