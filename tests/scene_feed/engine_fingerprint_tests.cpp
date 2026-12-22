// discovery.1: the engine fingerprint (scene_feed/engine_fingerprint.h) on example game layouts, and its parsers on
// their own.
#include "scene_feed/engine_fingerprint.h"
#include "scene_feed/discovery_status.h"
#include "ui_status_json.h"
#include <cstdio>
#include <string>

using namespace scene_feed::engine_fingerprint;

namespace
{
int failures = 0;
void Check(bool condition, const std::string& what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++failures;
}

void Table()
{
    size_t malformed = 99;
    const auto parsed = ParseSignatures(kSignatures, &malformed);
    Check(malformed == 0, "every signature line parses");
    Check(parsed.size() == Signatures().size() && parsed.size() >= 40, "the table has its signatures");
    bool named = true;
    for (const Signature& signature : parsed)
        named = named && std::string(EngineDisplayName(signature.engine)) != "Unknown";
    Check(named, "every engine in the table has a display name");
    size_t bad = 0;
    ParseSignatures("unity strong exedir\nunity medium exedir x\nunity strong nowhere x\n# comment only\n\n", &bad);
    Check(bad == 3, "malformed lines are counted and left out");
}

void Globs()
{
    Check(Glob("*.bdt", "data0.bdt"), "glob: suffix");
    Check(!Glob("*.bdt", "data0.bdt.bak"), "glob: suffix is anchored");
    Check(Glob("engine.*retail.dll", "engine.buildinfo_win64_retail.dll"), "glob: middle run");
    Check(Glob("unitycrashhandler*.exe", "UnityCrashHandler64.exe"), "glob: case ignored");
    Check(Glob("*", ""), "glob: star matches nothing");
    Check(!Glob("a*b", "acd"), "glob: no match");
    Check(Expand("{stem}_data\\", "big walk") == "big walk_data\\", "stem expands with spaces");
}

void Versions()
{
    Check(UnityVersion("     ] |            5.6.5p4         ") == "5.6.5p4", "Unity 5.6 header (The Forest)");
    Check(UnityVersion("UnityFS     5.x.x 6000.3.17f1       E") == "6000.3.17f1", "UnityFS bundle skips 5.x.x");
    Check(UnityVersion("         2019.4.36f1         9  @ a") == "2019.4.36f1", "Unity 2019 header (Subnautica)");
    Check(UnityVersion("no version 1.2.3 here").empty(), "a version needs its release letter");
    std::string flavour;
    Check(UnrealVersion("++UE4+Release-4.21", &flavour) == "4.21" && flavour == "ue4", "Unreal 4.21 branch");
    Check(UnrealVersion("++UE5+Release-5.3", &flavour) == "5.3" && flavour == "ue5", "Unreal 5.3 branch");
    Check(UnrealVersion("++Fortnite+Release-30.10", &flavour).empty(), "a project branch is not an engine version");
    // gameprofile.1: from the version resource; the versions are those of games in the logs.
    flavour.clear();
    Check(UnrealFileVersion("4.27.2.0", &flavour) == "4.27" && flavour == "ue4", "Unreal 4.27 file version (Grounded)");
    Check(UnrealFileVersion("5.4.4.0", &flavour) == "5.4" && flavour == "ue5", "Unreal 5.4 file version (Abiotic Factor)");
    flavour.clear();
    for (const char* own : {"1.36.187.0", "1.0.0.0", "4.0.0.0", "5.0.0.0", "4.28.0.0", "4.2.0.1042", "5.4.4", "5.4.4.0.1", "", "5..4.0", "x.4.4.0"})
        Check(UnrealFileVersion(own, &flavour).empty() && flavour.empty(), std::string("a game's own version is not the engine's: ") + own);
}

void Flavours()
{
    Observation subnautica;
    subnautica.stem = "subnautica";
    subnautica[Place::eExeDir] = {"subnautica_data\\", "monobleedingedge\\"};
    subnautica[Place::eData] = {"globalgamemanagers", "managed\\"};
    subnautica[Place::eManaged] = {"assembly-csharp.dll", "unityengine.dll"};
    Verdict verdict = Identify(subnautica);
    Check(verdict.flavour == "mono" && verdict.pipeline == "built-in", "Unity on Mono, built-in pipeline");
    subnautica[Place::eManaged].push_back("unity.renderpipelines.universal.runtime.dll");
    Check(Identify(subnautica).pipeline == "urp", "Unity URP from its assembly");
    subnautica[Place::eManaged].push_back("unity.renderpipelines.high-definition.runtime.dll");
    Check(Identify(subnautica).pipeline == "hdrp", "Unity HDRP from its assembly");

    Observation bloons;
    bloons.stem = "bloonstd6";
    bloons[Place::eExeDir] = {"bloonstd6_data\\", "gameassembly.dll"};
    bloons[Place::eData] = {"globalgamemanagers", "il2cpp_data\\"};
    verdict = Identify(bloons);
    Check(verdict.flavour == "il2cpp" && verdict.pipeline.empty(), "Unity on IL2CPP, pipeline not read");

    // The Forest: the VR executable's UnityPlayer.dll lies beside the game, not loaded, and is not evidence.
    Observation forest;
    forest.stem = "theforest";
    forest[Place::eExeDir] = {"unityplayer.dll", "theforestvr_data\\"};
    Check(Identify(forest).engine.empty(), "an unloaded UnityPlayer.dll and another executable's _Data claim nothing");

    // Fallout 4, as its log of 22 Dec 2026 lists the folder.
    Observation fallout;
    fallout.stem = "fallout4";
    fallout[Place::eExe] = {"fallout4.exe"};
    fallout[Place::eExeDir] = {"bink2w64.dll", "creations\\", "data\\", "fallout4.ccc", "fallout4\\", "fallout4_default.ini", "high.ini"};
    fallout.fileVersion = "1.11.240.0";
    verdict = Identify(fallout);
    Check(verdict.engine == "creation" && verdict.confidence == Confidence::eKnown && verdict.version.empty() && !Tested(verdict),
        "Creation Engine is identified and is new to SceneFeed");
    fallout[Place::eExeDir] = {"data\\", "game_default.ini"};
    Check(Identify(fallout).engine.empty(), "a data folder and a default ini alone claim nothing");

    Observation ue5;
    ue5[Place::eLayout] = {"binaries"};
    ue5[Place::eExe] = {"game-win64-shipping.exe"};
    ue5.unrealBranch = "++UE5+Release-5.4";
    verdict = Identify(ue5);
    Check(verdict.engine == "unreal" && verdict.version == "5.4" && verdict.flavour == "ue5" && !Tested(verdict),
        "Unreal 5 is identified and is new to SceneFeed");
    ue5.fileVersion = "4.27.2.0";
    Check(Identify(ue5).version == "5.4", "the branch comes before the file version");
    ue5.unrealBranch = "++UE4+Release-4.27";
    Check(Tested(Identify(ue5)), "Unreal 4 is tested");
    ue5.unrealBranch.clear();
    verdict = Identify(ue5);
    Check(verdict.version == "4.27" && verdict.flavour == "ue4", "without a branch the file version says it");
    ue5.fileVersion = "1.36.187.0";
    verdict = Identify(ue5);
    Check(verdict.engine == "unreal" && verdict.version.empty() && verdict.flavour.empty(), "neither: Unreal of an unknown version");

    Observation weak;
    weak[Place::eExeDir] = {"data\\", "unitycrashhandler64.exe", "audiogroup1.dat"};
    Check(Identify(weak).engine.empty(), "weak evidence alone claims nothing");
}

void Stores()
{
    Observation none;
    Check(std::string(Store("d:\\games\\steamapps\\common\\subnautica\\subnautica.exe", none)) == "steam", "Steam path");
    Check(std::string(Store("c:\\program files\\windowsapps\\game\\game.exe", none)) == "xbox", "Xbox path");
    Observation epic;
    epic[Place::eRoot] = {".egstore\\"};
    Check(std::string(Store("d:\\epic games\\game\\game.exe", epic)) == "epic", "Epic manifest folder");
    Observation gog;
    gog[Place::eExeDir] = {"goggame-1207658924.info"};
    Check(std::string(Store("d:\\gog games\\game\\game.exe", gog)) == "gog", "GOG info file");
    Check(std::string(Store("d:\\games\\game.exe", none)) == "unknown", "no store");
}

// The card's status fields as the status file carries them: the menu's reader (ui_status_json::CompleteObject) takes
// the whole status only as one flat object, so a nested "discovery" object kept the menu waiting (KSP2, 5 Dec).
void CardStatus()
{
    namespace discovery = scene_feed::discovery;
    discovery::StatusFields fields;
    fields.engine = "unity";
    fields.engineName = "Unity";
    fields.version = "6000.6.8f1";
    fields.flavour = "mono";
    fields.pipeline = "urp";
    fields.confidence = "known";
    fields.tested = true;
    fields.store = "steam";
    fields.wayIn = "winmm.dll";
    fields.api = "d3d12";
    fields.feed = "available";
    fields.swapChains = 1;
    const std::string status = "{\"version\":41,\"pid\":1" + discovery::StatusText(fields) + "}";
    Check(ui_status_json::CompleteObject(status), "card fields: the menu takes the status");
    Check(status.find("\"discoveryEngine\":\"unity\"") != std::string::npos
        && status.find("\"discoverySwapChains\":1}") != std::string::npos, "card fields: flat discovery* keys");
    Check(status.find('[') == std::string::npos && status.find('{', 1) == std::string::npos, "card fields: nothing nested");
    // A refusal or path with quotes, backslashes, control characters and bytes past ASCII.
    fields.feed = "blocked \"by\" C:\\Games\\x\ty\n\xc3\xa9";
    fields.version.clear();
    const std::string odd = "{\"version\":41" + discovery::StatusText(fields) + "}";
    Check(ui_status_json::CompleteObject(odd), "card fields: escaped text still a complete status");
    Check(odd.find("\"discoveryFeed\":\"blocked \\\"by\\\" C:\\\\Games\\\\xy\"") != std::string::npos,
        "card fields: quotes and backslashes escaped, control and non-ASCII bytes dropped");
    // The rule itself: the earlier nested form is turned down.
    Check(!ui_status_json::CompleteObject("{\"version\":41,\"discovery\":{\"engine\":\"unity\"}}"),
        "a nested object is turned down");
}
}

int main()
{
    Table();
    Globs();
    Versions();
    Flavours();
    Stores();
    CardStatus();
    std::printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
