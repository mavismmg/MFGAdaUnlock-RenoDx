// slota.1: the SceneFeed DLSS-G seat's reading of NVIDIA's driver cache (driver_cache_policy.h). The manifest text is
// the shape of C:\ProgramData\NVIDIA\NGX\models\nvngx_config.txt on driver 2.14.16 / 310.9.16 (3 Dec 2026), CRLF.
#include "scene_feed/driver_cache_policy.h"
#include <cstdio>
#include <string>

using namespace scene_feed::driver_cache;

namespace {
int failures = 0;
void Check(bool condition, const char* what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++failures;
}
bool Same(const Version& v, uint32_t major, uint32_t minor, uint32_t build)
{
    return v.major == major && v.minor == minor && v.build == build;
}

const char* kManifest =
    "[sl_sdk_0]\r\napp_E658703 = 2.14.16\r\n\r\n"
    "[sl_common_0]\r\napp_E658703 = 2.14.16\r\n\r\n"
    "[sl_dlss_0]\r\napp_E658703 = 2.14.15\r\n\r\n"
    "[sl_dlss_g_0]\r\napp_E658703 = 2.14.16\r\n\r\n"
    "[sl_pcl_0]\r\napp_E658703 = 2.14.16\r\n\r\n"
    "[sl_reflex_0]\r\napp_E658703 = 2.14.16\r\n\r\n"
    "[dlss]\r\napp_B9DB4F4 = 1.0.108\r\napp_E658702 = 0.0.0\r\napp_E658700 = 310.9.16\r\n\r\n"
    "[dlssg]\r\napp_E658700 = 310.9.16\r\n\r\n"
    "[sl_dlss_g_override_0]\r\napp_E658703 = 9.9.9\r\n\r\n"
    "[sl_nis_0]\r\napp_E658703 = 0.0.0\r\n";

Folder FullFolder()
{
    Folder folder;
    folder.interposer = folder.plugins = folder.dlssgModel = folder.dlssPlugin = folder.dlssModel = true;
    return folder;
}
Folder InterposerOnly()
{
    Folder folder;
    folder.interposer = true;
    return folder;
}
Offer FullCache()
{
    Offer offer;
    offer.plugins = offer.dlssPlugin = offer.dlssgModel = offer.dlssModel = true;
    return offer;
}
}

int main()
{
    // ---- the manifest
    Check(Same(ManifestVersion(kManifest, "sl_common_0", kPluginKey), 2, 14, 16), "sl_common_0 2.14.16");
    Check(Same(ManifestVersion(kManifest, "sl_dlss_0", kPluginKey), 2, 14, 15), "sl_dlss_0 is its own section");
    Check(Same(ManifestVersion(kManifest, "sl_dlss_g_0", kPluginKey), 2, 14, 16), "sl_dlss_g_0 not the override's 9.9.9");
    Check(Same(ManifestVersion(kManifest, "dlssg", kModelKey), 310, 9, 16), "dlssg model 310.9.16");
    Check(Same(ManifestVersion(kManifest, "dlss", kModelKey), 310, 9, 16), "dlss model key among others");
    Check(ManifestVersion(kManifest, "dlss", kPluginKey).Zero(), "dlss has no plug-in key");
    Check(ManifestVersion(kManifest, "sl_nis_0", kPluginKey).Zero(), "0.0.0 is not downloaded");
    Check(ManifestVersion(kManifest, "sl_deepdvc_0", kPluginKey).Zero(), "absent section");
    Check(ManifestVersion("", "sl_common_0", kPluginKey).Zero(), "empty manifest");
    Check(ManifestVersion("[sl_common_0]\napp_E658703 = 2.14\n", "sl_common_0", kPluginKey).Zero(), "two parts refused");
    Check(ManifestVersion("[sl_common_0]\napp_E658703 = 2.14.x\n", "sl_common_0", kPluginKey).Zero(), "junk refused");
    Check(ManifestVersion("[sl_common_0]\napp_E6587030 = 2.14.16\n", "sl_common_0", kPluginKey).Zero(), "longer key refused");
    Check(Same(ManifestVersion("[sl_common_0]\napp_E658703=2.14.16", "sl_common_0", kPluginKey), 2, 14, 16),
        "no spaces, no final newline");
    Check(ManifestVersion("[sl_common_0]\n\n[x]\napp_E658703 = 2.14.16\n", "sl_common_0", kPluginKey).Zero(),
        "a key under the next section is not the section's");

    // ---- folder names (sl::Version::toWStrOTAId)
    Check(VersionFolder({2, 14, 16}) == L"134672", "2.14.16 -> 134672");
    Check(VersionFolder({310, 9, 16}) == L"20318480", "310.9.16 -> 20318480");

    // ---- the plan
    Plan plan = Choose(InterposerOnly(), FullCache(), true);
    Check(plan.usable && plan.driverPlugins && plan.allowDownload && plan.dlss, "interposer + full cache: everything from the driver");

    plan = Choose(Folder{}, FullCache(), true);
    Check(!plan.usable && std::string(plan.missing) == "missing_sl.interposer.dll", "no interposer: not usable");

    plan = Choose(InterposerOnly(), Offer{}, true);
    Check(!plan.usable && std::string(plan.missing) == "driver_files_not_downloaded", "empty cache, no folder files");

    Offer noModel = FullCache();
    noModel.dlssgModel = false;
    plan = Choose(InterposerOnly(), noModel, true);
    Check(!plan.usable && std::string(plan.missing) == "driver_files_not_downloaded", "plug-ins without the DLSS-G model");

    plan = Choose(FullFolder(), Offer{}, true);
    Check(plan.usable && !plan.driverPlugins && plan.allowDownload && plan.dlss, "full folder, empty cache: folder, downloads asked");

    Offer noSlDlss = FullCache();
    noSlDlss.dlssPlugin = false;
    plan = Choose(FullFolder(), noSlDlss, true);
    Check(plan.usable && plan.driverPlugins && !plan.dlss,
        "cache without sl_dlss: DLSS left out so the downloaded set stays whole");

    Folder modelOnly = InterposerOnly();
    modelOnly.dlssgModel = true;
    Offer pluginsOnly;
    pluginsOnly.plugins = pluginsOnly.dlssPlugin = true;
    plan = Choose(modelOnly, pluginsOnly, true);
    Check(plan.usable && plan.driverPlugins && !plan.dlss, "cache plug-ins, folder DLSS-G model, no DLSS model anywhere");

    plan = Choose(FullFolder(), FullCache(), false);
    Check(plan.usable && !plan.driverPlugins && !plan.allowDownload && plan.dlss, "DriverFiles=0: folder only, no OTA flags");

    plan = Choose(InterposerOnly(), FullCache(), false);
    Check(!plan.usable && std::string(plan.missing) == "missing_sl.common.dll", "DriverFiles=0 ignores the cache");

    Folder partial = FullFolder();
    partial.plugins = false;
    partial.firstMissingPlugin = "missing_sl.pcl.dll";
    plan = Choose(partial, FullCache(), false);
    Check(!plan.usable && std::string(plan.missing) == "missing_sl.pcl.dll", "DriverFiles=0 names the missing plug-in");

    // ---- slota.2: the driver's own DLSS-G model, and NVIDIA's updater for the plug-ins
    Driver both;
    both.dlssg = both.updater = true;
    Offer pluginsNoModels;
    pluginsNoModels.plugins = pluginsNoModels.dlssPlugin = true;
    plan = Choose(InterposerOnly(), pluginsNoModels, true, both);
    Check(plan.usable && plan.driverPlugins && plan.driverDlssg && !plan.dlss && !plan.download,
        "cached plug-ins, no model anywhere: DLSS-G on the driver's own model, no DLSS");
    Driver updaterOnly;
    updaterOnly.updater = true;
    plan = Choose(InterposerOnly(), pluginsNoModels, true, updaterOnly);
    Check(!plan.usable && !plan.download && std::string(plan.missing) == "driver_files_not_downloaded",
        "no model anywhere and no driver model: not usable, and the updater is no help");
    plan = Choose(InterposerOnly(), FullCache(), true, both);
    Check(plan.usable && !plan.driverDlssg && plan.dlss, "a downloaded model: the driver's is not the one counted");
    plan = Choose(InterposerOnly(), Offer{}, true, both);
    Check(!plan.usable && plan.download && std::string(plan.missing) == "driver_files_downloading",
        "no plug-ins anywhere: NVIDIA's updater fetches them");
    Driver modelOnlyDriver;
    modelOnlyDriver.dlssg = true;
    plan = Choose(InterposerOnly(), Offer{}, true, modelOnlyDriver);
    Check(!plan.usable && !plan.download && std::string(plan.missing) == "driver_files_not_downloaded",
        "no plug-ins and no usable updater: not downloaded");
    plan = Choose(FullFolder(), Offer{}, true, both);
    Check(plan.usable && !plan.download && !plan.driverPlugins && !plan.driverDlssg, "a full folder needs no updater");
    plan = Choose(InterposerOnly(), Offer{}, false, both);
    Check(!plan.usable && !plan.download && std::string(plan.missing) == "missing_sl.common.dll",
        "DriverFiles=0: no updater, no driver model");
    plan = Choose(Folder{}, Offer{}, true, both);
    Check(!plan.usable && !plan.download && std::string(plan.missing) == "missing_sl.interposer.dll",
        "no interposer: nothing is fetched");

    // ---- alpha.43: NVIDIA's updater for the DLSS model, which has no driver fallback
    plan = Choose(InterposerOnly(), pluginsNoModels, true, both);
    Check(plan.downloadDlss, "cached plug-ins, no DLSS model anywhere: the updater fetches it");
    plan = Choose(InterposerOnly(), FullCache(), true, both);
    Check(!plan.downloadDlss, "a cached DLSS model: nothing to fetch");
    Folder dlssModelOnly = InterposerOnly();
    dlssModelOnly.dlssModel = true;
    plan = Choose(dlssModelOnly, pluginsNoModels, true, both);
    Check(!plan.downloadDlss, "a DLSS model in the folder: nothing to fetch");
    plan = Choose(InterposerOnly(), Offer{}, true, both);
    Check(plan.download && plan.downloadDlss, "nothing anywhere: plug-ins and the DLSS model are both fetched");
    plan = Choose(InterposerOnly(), pluginsNoModels, true, modelOnlyDriver);
    Check(!plan.downloadDlss, "no usable updater: the DLSS model is not fetched");
    plan = Choose(InterposerOnly(), pluginsNoModels, false, both);
    Check(!plan.downloadDlss, "DriverFiles=0: nothing is fetched");
    plan = Choose(Folder{}, Offer{}, true, both);
    Check(!plan.downloadDlss, "no interposer: nothing is fetched");
    Check(std::string(DlssDownloadReason(Download::eRunning)) == "dlss_downloading", "DLSS reason: running");
    Check(std::string(DlssDownloadReason(Download::eFetched)) == "dlss_downloaded", "DLSS reason: fetched");
    Check(std::string(DlssDownloadReason(Download::eFailed)) == "dlss_not_downloaded", "DLSS reason: failed");
    Check(std::string(DlssDownloadReason(Download::eNone)) == "dlss_not_downloaded", "DLSS reason: not started");
    Check(ModelUpdaterArguments("dlss") == L"-api update -cmsid 3 -feature dlss -gpuarch 0x160 -bootstrap",
        "DLSS model arguments: the generic channel, architecture 0x160, as NGX launches the updater");
    Check(ModelUpdaterArguments("").empty() && ModelUpdaterArguments("dl ss").empty()
        && ModelUpdaterArguments("dlss -cmsid 0").empty() && ModelUpdaterArguments("DLSS").empty(),
        "a feature name the updater would refuse, or one that adds arguments: no arguments");

    Check(std::string(DownloadReason(Download::eRunning)) == "driver_files_downloading", "reason: running");
    Check(std::string(DownloadReason(Download::eFetched)) == "driver_files_downloaded", "reason: fetched");
    Check(std::string(DownloadReason(Download::eFailed)) == "driver_files_not_downloaded", "reason: failed");
    Check(std::string(DownloadReason(Download::eNone)) == "driver_files_not_downloaded", "reason: not started");

    Check(DriverVersion(16, 2124) == 62124, "32.0.16.2124 is driver 621.24");
    Check(DriverVersion(15, 6590) == 56590, "32.0.15.6590 is driver 565.90");
    Check(DriverVersion(15, 6585) >= kUpdaterMinimumDriver && DriverVersion(15, 6094) < kUpdaterMinimumDriver,
        "565 is the first driver with -bootstrap on -api update");
    Check(DriverVersion(16, 12345) == 0, "a fourth part over 9999 is no driver version");

    Check(UpdaterArguments(0x190) == L"-cmsid 0 -feature sl_sdk_0 -api update -type zip -gpuarch 0x190 -bootstrap -optional",
        "updater arguments as Streamline 2.14 passes them (Ada)");
    Check(UpdaterArguments(0x1B0).find(L"-gpuarch 0x1B0 ") != std::wstring::npos, "architecture in upper-case hex");
    Check(UpdaterArguments(0x70).find(L"-gpuarch 0x070 ") != std::wstring::npos, "three digits");
    Check(UpdaterArguments(0).empty() && UpdaterArguments(0x1000).empty(), "no architecture, or one too large: no arguments");

    const wchar_t* systemFolder = L"C:\\Windows\\system32";
    Check(InDriverStore(L"C:\\WINDOWS\\System32\\DriverStore\\FileRepository\\nv_dispi.inf_amd64_81cce6c273d405a6", systemFolder),
        "the driver store, case ignored");
    Check(!InDriverStore(L"C:\\Program Files\\NVIDIA Corporation\\NVIDIA NGX", systemFolder), "outside the driver store");
    Check(!InDriverStore(L"C:\\Windows\\System32\\DriverStore\\FileRepository\\", systemFolder), "the store itself, no folder");
    Check(!InDriverStore(L"C:\\Windows\\System32\\DriverStore\\FileRepository\\x\\..\\..\\..\\Temp", systemFolder),
        "no climbing out");
    Check(!InDriverStore(L"D:\\Windows\\System32\\DriverStore\\FileRepository\\nv", systemFolder), "another drive");

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
